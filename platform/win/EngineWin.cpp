// Windows engine: Windows.Graphics.Capture (window) -> ncnn/Vulkan RIFE motion once per source frame
// -> Direct3D 11 warp/blend at the display refresh rate in a click-through DirectComposition overlay
// that sits directly above the player window in z-order.
//
// Threads:
//   main (UI)      start/stop, callbacks to the app (via a message-only window)
//   capture        WGC FrameArrived (free-threaded pool): copy frame, downscale + read back for motion
//   motion         FlowNet (ncnn + Vulkan) on the newest pending pair
//   overlay        owns the overlay window; tracks the target and renders/presents each vblank

#include <unknwn.h>
#include <inspectable.h>
#include <windows.h>

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Engine.h"
#include "FlowNet.h"
#include "FramePacer.h"
#include "ShadersWin.h"

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

using Microsoft::WRL::ComPtr;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;

namespace sixtyfps {

namespace {

double Now()
{
    static const double freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return (double)f.QuadPart;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart / freq;
}

std::string Utf8(const std::wstring& w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Wide(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string ExeDir()
{
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf, n);
    return Utf8(p.substr(0, p.find_last_of(L"\\/")));
}

bool IsCloaked(HWND h)
{
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked;
}

// Visible window bounds (without the invisible resize borders) in physical pixels.
RECT FrameBounds(HWND h)
{
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))))
        GetWindowRect(h, &r);
    return r;
}

// "VLC media player" from the exe's version info, else the file name without ".exe".
std::string AppName(HWND h)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc)
        return "?";
    wchar_t path[MAX_PATH];
    DWORD len = MAX_PATH;
    std::wstring exe;
    if (QueryFullProcessImageNameW(proc, 0, path, &len))
        exe.assign(path, len);
    CloseHandle(proc);
    if (exe.empty())
        return "?";

    DWORD dummy = 0;
    const DWORD size = GetFileVersionInfoSizeW(exe.c_str(), &dummy);
    if (size) {
        std::vector<char> data(size);
        struct LangCp { WORD lang, cp; }* tr = nullptr;
        UINT trLen = 0;
        if (GetFileVersionInfoW(exe.c_str(), 0, size, data.data()) &&
            VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", (void**)&tr, &trLen) && trLen >= sizeof(LangCp)) {
            wchar_t key[64];
            swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
            wchar_t* desc = nullptr;
            UINT descLen = 0;
            if (VerQueryValueW(data.data(), key, (void**)&desc, &descLen) && descLen > 1)
                return Utf8(std::wstring(desc, descLen - 1));
        }
    }
    std::wstring name = exe.substr(exe.find_last_of(L"\\/") + 1);
    if (name.size() > 4 && _wcsicmp(name.c_str() + name.size() - 4, L".exe") == 0)
        name.resize(name.size() - 4);
    return Utf8(name);
}

const UINT kMsgTargetClosed = WM_APP + 1;

ComPtr<ID3DBlob> CompileShader(const char* entry, const char* target, std::string* error)
{
    ComPtr<ID3DBlob> code, errors;
    const HRESULT hr = D3DCompile(kSFShaderSource, sizeof(kSFShaderSource) - 1, "sixtyfps", nullptr, nullptr, entry,
                                  target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr) && error)
        *error = std::string("shader ") + entry + ": " +
                 (errors ? std::string((const char*)errors->GetBufferPointer(), errors->GetBufferSize()) : "compile failed");
    return SUCCEEDED(hr) ? code : nullptr;
}

struct BlendParams {
    float t;
    int mode;
    float invFlowSize[2];
    float texel[2];
    float pad[2];
};
static_assert(sizeof(BlendParams) % 16 == 0, "constant buffer size must be a multiple of 16");

struct Frame {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    std::vector<float> lowres; // planar RGB at the motion resolution (empty when not interpolating)
    double time = 0;
    int w = 0, h = 0;
};
using FramePtr = std::shared_ptr<Frame>;

struct Flow {
    ComPtr<ID3D11ShaderResourceView> flow, mask;
};

struct Pair {
    FramePtr a, b;
    std::shared_ptr<Flow> flow;
    double start = 0, interval = 0;
};
using PairPtr = std::shared_ptr<Pair>;

} // namespace

// ---------------------------------------------------------------------------------------------
// Window list / permissions

std::vector<WindowInfo> ListWindows()
{
    struct Ctx { std::vector<WindowInfo> out; DWORD self; } ctx{{}, GetCurrentProcessId()};
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto& c = *reinterpret_cast<Ctx*>(lp);
            if (!IsWindowVisible(h) || IsIconic(h) || IsCloaked(h))
                return TRUE;
            if (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)
                return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid == c.self)
                return TRUE;
            wchar_t title[512];
            const int n = GetWindowTextW(h, title, 512);
            if (n <= 0)
                return TRUE;
            const RECT r = FrameBounds(h);
            const int w = r.right - r.left, ht = r.bottom - r.top;
            if (w < 200 || ht < 120)
                return TRUE;
            WindowInfo wi;
            wi.id = (uint64_t)(uintptr_t)h;
            wi.app = AppName(h);
            wi.title = Utf8(std::wstring(title, n));
            wi.width = w;
            wi.height = ht;
            c.out.push_back(std::move(wi));
            return TRUE;
        },
        (LPARAM)&ctx);
    return ctx.out;
}

bool HasCapturePermission()
{
    try {
        return wgc::GraphicsCaptureSession::IsSupported(); // Windows 10 1803+; window capture needs 1903+
    } catch (...) {
        return false;
    }
}

void RequestCapturePermission() {}

// ---------------------------------------------------------------------------------------------
// Engine

class EngineWin final : public Engine {
public:
    EngineWin()
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = &EngineWin::MsgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"SixtyFPSEngineMsg";
        RegisterClassW(&wc);
        msgWnd_ = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        SetWindowLongPtrW(msgWnd_, GWLP_USERDATA, (LONG_PTR)this);
    }

    ~EngineWin() override
    {
        stop();
        if (msgWnd_)
            DestroyWindow(msgWnd_);
    }

    bool start(uint64_t windowId, const EngineOptions& options, std::string* error) override
    {
        stop();
        auto fail = [&](const std::string& msg) {
            if (error)
                *error = msg;
            stop();
            return false;
        };
        HWND target = (HWND)(uintptr_t)windowId;
        if (!IsWindow(target))
            return fail("the window no longer exists");
        if (!HasCapturePermission())
            return fail("window capture needs Windows 10 version 1903 or later");

        target_ = target;
        info_ = {};
        info_.id = windowId;
        info_.app = AppName(target);
        wchar_t title[512];
        info_.title = Utf8(std::wstring(title, std::max(0, GetWindowTextW(target, title, 512))));
        options_ = options;
        interp_ = options.interpolate;

        std::string err;
        if (!createDevice(&err))
            return fail(err);

        // Capture item for the window.
        try {
            auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            winrt::check_hresult(interop->CreateForWindow(target, winrt::guid_of<wgc::GraphicsCaptureItem>(),
                                                          winrt::put_abi(item_)));
        } catch (const winrt::hresult_error& e) {
            return fail("cannot capture this window (" + Utf8(e.message().c_str()) + ")");
        }
        const auto size = item_.Size();
        info_.width = size.Width;
        info_.height = size.Height;

        // Motion model resolution (same rule as macOS).
        int fw = 480, fh = 288;
        if (options.quality == MotionQuality::Balanced ||
            (options.quality == MotionQuality::Auto && size.Width <= 1400))
            fw = 640, fh = 384;
        flowNet_ = std::make_unique<FlowNet>();
        if (!flowNet_->init(ExeDir() + "\\models\\rife-v4.6", fw, fh, &err))
            return fail("motion model: " + err);
        motionNote_ = std::to_string(fw) + "x" + std::to_string(fh) + " on " + flowNet_->gpuName();
        if (!createSmallTargets(fw, fh, &err))
            return fail(err);

        // Workers.
        running_ = true;
        motionThread_ = std::thread([this] { motionLoop(); });
        overlayReady_ = false;
        overlayThread_ = std::thread([this] { overlayLoop(); });
        {
            std::unique_lock<std::mutex> lock(m_);
            cv_.wait_for(lock, std::chrono::seconds(5), [this] { return overlayReady_; });
        }
        if (!overlayHwnd_)
            return fail("cannot create the overlay window");

        // Start capturing.
        try {
            pool_ = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                winrtDevice_, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size);
            poolSize_ = size;
            frameToken_ = pool_.FrameArrived([this](auto& pool, auto&) { onFrameArrived(pool); });
            closedToken_ = item_.Closed([this](auto&, auto&) { PostMessageW(msgWnd_, kMsgTargetClosed, 0, 0); });
            session_ = pool_.CreateCaptureSession(item_);
            try { session_.IsCursorCaptureEnabled(false); } catch (...) {} // Windows 10 2004+
            try { session_.IsBorderRequired(false); } catch (...) {}        // Windows 10 2104+ / 11
            session_.StartCapture();
        } catch (const winrt::hresult_error& e) {
            return fail("capture failed to start (" + Utf8(e.message().c_str()) + ")");
        }
        return true;
    }

    void stop() override
    {
        if (session_) {
            try { session_.Close(); } catch (...) {}
            session_ = nullptr;
        }
        if (pool_) {
            try {
                pool_.FrameArrived(frameToken_);
                pool_.Close();
            } catch (...) {}
            pool_ = nullptr;
        }
        if (item_) {
            try { item_.Closed(closedToken_); } catch (...) {}
            item_ = nullptr;
        }
        {
            std::lock_guard<std::mutex> lock(m_);
            running_ = false;
        }
        cv_.notify_all();
        if (motionThread_.joinable())
            motionThread_.join();
        if (overlayThread_.joinable()) {
            if (overlayHwnd_)
                PostMessageW(overlayHwnd_, WM_CLOSE, 0, 0);
            overlayThread_.join();
        }
        overlayHwnd_ = nullptr;
        std::lock_guard<std::mutex> lock(m_);
        ready_.clear();
        pending_.reset();
        prev_.reset();
        flowNet_.reset();
        target_ = nullptr;
        {
            // A FrameArrived callback may still be finishing on a capture thread.
            std::lock_guard<std::mutex> c(ctxM_);
            smallRT_.Reset();
            smallRTV_.Reset();
            smallStaging_.Reset();
        }
        visible_ = false;
    }

    bool running() const override { return target_ != nullptr && running_; }

    void setInterpolation(bool on) override
    {
        std::lock_guard<std::mutex> lock(m_);
        interp_ = on;
        if (!on) {
            ready_.clear();
            prev_.reset();
        }
    }

    bool interpolation() const override { return interp_; }

    WindowInfo target() const override { return info_; }

    std::string description() const override
    {
        return "Windows.Graphics.Capture at " + std::to_string(info_.width) + "x" + std::to_string(info_.height) +
               ", motion " + motionNote_;
    }

    EngineStats takeStats() override
    {
        std::lock_guard<std::mutex> lock(m_);
        EngineStats st;
        st.sourceFrames = srcFrames_;
        st.detectedFps = pacer_.sourceFps();
        st.outputFrames = outFrames_;
        st.distinctFrames = distinct_;
        st.motionMs = flows_ ? flowMs_ / flows_ : 0.0;
        st.late = late_;
        st.skipped = dropped_;
        st.overlayVisible = visible_;
        st.interpolating = interp_ && flowNet_ != nullptr;
        srcFrames_ = outFrames_ = distinct_ = flows_ = dropped_ = late_ = 0;
        flowMs_ = 0;
        return st;
    }

    void setOnTargetClosed(std::function<void()> callback) override { onClosed_ = std::move(callback); }

    void dumpFrames(const std::string& dir) override
    {
        std::lock_guard<std::mutex> lock(m_);
        dumpDir_ = dir;
        dumpLeft_ = 12;
    }

private:
    // ---- main-thread messages ----
    static LRESULT CALLBACK MsgProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == kMsgTargetClosed) {
            auto* self = reinterpret_cast<EngineWin*>(GetWindowLongPtrW(h, GWLP_USERDATA));
            if (self && self->target_) {
                self->stop();
                if (self->onClosed_)
                    self->onClosed_();
            }
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    // ---- D3D setup ----
    bool createDevice(std::string* error)
    {
        if (device_)
            return true;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                       levels, 2, D3D11_SDK_VERSION, &device_, nullptr, &ctx_);
        if (FAILED(hr)) {
            *error = "Direct3D 11 is not available";
            return false;
        }
        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(ctx_.As(&mt)))
            mt->SetMultithreadProtected(TRUE); // WGC and our threads share the device

        ComPtr<IDXGIDevice> dxgi;
        device_.As(&dxgi);
        winrt::com_ptr<::IInspectable> insp;
        if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put()))) {
            *error = "cannot share the Direct3D device with Windows.Graphics.Capture";
            return false;
        }
        winrtDevice_ = insp.as<wgd::Direct3D11::IDirect3DDevice>();

        auto vs = CompileShader("fullscreen_vs", "vs_5_0", error);
        auto ps = CompileShader("interpolate_ps", "ps_5_0", error);
        auto ds = CompileShader("downscale_ps", "ps_5_0", error);
        if (!vs || !ps || !ds)
            return false;
        device_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_);
        device_->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &interpPs_);
        device_->CreatePixelShader(ds->GetBufferPointer(), ds->GetBufferSize(), nullptr, &downPs_);

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        device_->CreateSamplerState(&sd, &sampler_);

        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(BlendParams);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        device_->CreateBuffer(&bd, nullptr, &cbRender_);
        device_->CreateBuffer(&bd, nullptr, &cbCapture_);
        return vs_ && interpPs_ && downPs_ && sampler_ && cbRender_ && cbCapture_;
    }

    bool createSmallTargets(int w, int h, std::string* error)
    {
        fw_ = w;
        fh_ = h;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &smallRT_)) ||
            FAILED(device_->CreateRenderTargetView(smallRT_.Get(), nullptr, &smallRTV_))) {
            *error = "cannot allocate GPU memory";
            return false;
        }
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &smallStaging_))) {
            *error = "cannot allocate GPU memory";
            return false;
        }
        return true;
    }

    // ---- capture thread ----
    void onFrameArrived(const wgc::Direct3D11CaptureFramePool& pool)
    {
        wgc::Direct3D11CaptureFrame frame{nullptr};
        try {
            frame = pool.TryGetNextFrame();
        } catch (...) {
            return;
        }
        if (!frame)
            return;
        const double arrival = Now();
        const auto content = frame.ContentSize();
        if (content.Width != poolSize_.Width || content.Height != poolSize_.Height) {
            // Window resized: new pool size; this frame is still usable (cropped to the content).
            poolSize_ = content;
            try {
                pool_.Recreate(winrtDevice_, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, content);
            } catch (...) {}
        }

        ComPtr<ID3D11Texture2D> src;
        {
            auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            if (FAILED(access->GetInterface(IID_PPV_ARGS(&src))))
                return;
        }
        D3D11_TEXTURE2D_DESC sdesc;
        src->GetDesc(&sdesc);
        const int w = std::min<int>(content.Width, sdesc.Width), h = std::min<int>(content.Height, sdesc.Height);
        if (w <= 0 || h <= 0)
            return;

        auto f = std::make_shared<Frame>();
        f->w = w;
        f->h = h;
        f->time = arrival;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &f->tex)) ||
            FAILED(device_->CreateShaderResourceView(f->tex.Get(), nullptr, &f->srv)))
            return;

        bool interp;
        {
            std::lock_guard<std::mutex> lock(m_);
            interp = interp_ && flowNet_ && running_;
        }
        {
            std::lock_guard<std::mutex> lock(ctxM_);
            D3D11_BOX box{0, 0, 0, (UINT)w, (UINT)h, 1};
            ctx_->CopySubresourceRegion(f->tex.Get(), 0, 0, 0, 0, src.Get(), 0, &box);
            if (interp)
                downscaleLocked(*f);
        }
        frame.Close(); // return the surface to the pool early

        std::lock_guard<std::mutex> lock(m_);
        if (!running_)
            return;
        // Players and browsers sometimes re-present an unchanged frame; skip those.
        if (prev_ && interp && !prev_->lowres.empty() && !f->lowres.empty()) {
            double diff = 0;
            const size_t n = f->lowres.size();
            for (size_t i = 0; i < n; i += 7)
                diff += std::fabs(f->lowres[i] - prev_->lowres[i]);
            if (diff / (n / 7.0) < 0.6 / 255.0)
                return;
        }
        srcFrames_++;
        auto pair = std::make_shared<Pair>();
        pair->start = pacer_.onSourceFrame(f->time);
        pair->interval = pacer_.interval();
        pair->a = prev_ ? prev_ : f;
        pair->b = f;
        prev_ = f;
        if (!interp || pair->a->lowres.empty() || f->lowres.empty() || pair->a->w != f->w || pair->a->h != f->h) {
            pair->a = f; // passthrough / first frame / resize: show the newest frame as is
            pair->start = 0;
            ready_.clear();
            ready_.push_back(pair);
            return;
        }
        if (pending_)
            dropped_++; // motion is behind: keep only the newest pair
        pending_ = pair;
        cv_.notify_all();
    }

    // Render the frame at the motion resolution and read it back as planar RGB float.
    void downscaleLocked(Frame& f)
    {
        if (!smallRTV_ || !smallStaging_)
            return;
        BlendParams p{};
        p.texel[0] = 1.0f / fw_;
        p.texel[1] = 1.0f / fh_;
        ctx_->UpdateSubresource(cbCapture_.Get(), 0, nullptr, &p, 0, 0);
        D3D11_VIEWPORT vp{0, 0, (float)fw_, (float)fh_, 0, 1};
        ctx_->RSSetViewports(1, &vp);
        ID3D11RenderTargetView* rtv = smallRTV_.Get();
        ctx_->OMSetRenderTargets(1, &rtv, nullptr);
        ctx_->IASetInputLayout(nullptr);
        ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx_->VSSetShader(vs_.Get(), nullptr, 0);
        ctx_->PSSetShader(downPs_.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srv = f.srv.Get();
        ctx_->PSSetShaderResources(0, 1, &srv);
        ID3D11SamplerState* s = sampler_.Get();
        ctx_->PSSetSamplers(0, 1, &s);
        ID3D11Buffer* cb = cbCapture_.Get();
        ctx_->PSSetConstantBuffers(0, 1, &cb);
        ctx_->Draw(3, 0);
        ID3D11ShaderResourceView* none[1] = {nullptr};
        ctx_->PSSetShaderResources(0, 1, none);
        ctx_->OMSetRenderTargets(0, nullptr, nullptr);
        ctx_->CopyResource(smallStaging_.Get(), smallRT_.Get());

        D3D11_MAPPED_SUBRESOURCE map;
        if (FAILED(ctx_->Map(smallStaging_.Get(), 0, D3D11_MAP_READ, 0, &map)))
            return;
        const size_t plane = (size_t)fw_ * fh_;
        f.lowres.resize(3 * plane);
        for (int y = 0; y < fh_; y++) {
            const uint8_t* row = (const uint8_t*)map.pData + (size_t)y * map.RowPitch;
            for (int x = 0; x < fw_; x++) {
                const size_t i = (size_t)y * fw_ + x;
                f.lowres[i] = row[4 * x + 0] * (1.0f / 255);
                f.lowres[plane + i] = row[4 * x + 1] * (1.0f / 255);
                f.lowres[2 * plane + i] = row[4 * x + 2] * (1.0f / 255);
            }
        }
        ctx_->Unmap(smallStaging_.Get(), 0);
    }

    // ---- motion thread ----
    void motionLoop()
    {
        std::vector<float> flow(4 * (size_t)fw_ * fh_), mask((size_t)fw_ * fh_), rgba(4 * (size_t)fw_ * fh_);
        for (;;) {
            PairPtr pair;
            {
                std::unique_lock<std::mutex> lock(m_);
                cv_.wait(lock, [this] { return !running_ || pending_; });
                if (!running_)
                    return;
                pair = std::move(pending_);
                pending_.reset();
            }
            const double t0 = Now();
            const bool ok = flowNet_->run(pair->a->lowres.data(), pair->b->lowres.data(), flow.data(), mask.data());
            std::shared_ptr<Flow> fl;
            if (ok) {
                const size_t plane = (size_t)fw_ * fh_;
                for (size_t i = 0; i < plane; i++) {
                    rgba[4 * i + 0] = flow[i];
                    rgba[4 * i + 1] = flow[plane + i];
                    rgba[4 * i + 2] = flow[2 * plane + i];
                    rgba[4 * i + 3] = flow[3 * plane + i];
                }
                fl = std::make_shared<Flow>();
                fl->flow = makeFloatTexture(rgba.data(), DXGI_FORMAT_R32G32B32A32_FLOAT, 16);
                fl->mask = makeFloatTexture(mask.data(), DXGI_FORMAT_R32_FLOAT, 4);
                if (!fl->flow || !fl->mask)
                    fl.reset();
            }
            const double now = Now();
            std::lock_guard<std::mutex> lock(m_);
            flows_++;
            flowMs_ += (now - t0) * 1000;
            if (now > pair->start)
                late_++;
            if (!fl)
                pair->a = pair->b; // degrade to a hard cut
            pair->flow = fl;
            if (interp_) {
                auto it = ready_.end();
                while (it != ready_.begin() && (*(it - 1))->start > pair->start)
                    --it;
                ready_.insert(it, pair);
                while (ready_.size() > 3)
                    ready_.pop_front();
            }
        }
    }

    ComPtr<ID3D11ShaderResourceView> makeFloatTexture(const float* data, DXGI_FORMAT fmt, UINT bytesPerPixel)
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = fw_;
        td.Height = fh_;
        td.MipLevels = td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{data, fw_ * bytesPerPixel, 0};
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11ShaderResourceView> srv;
        if (FAILED(device_->CreateTexture2D(&td, &init, &tex)) ||
            FAILED(device_->CreateShaderResourceView(tex.Get(), nullptr, &srv)))
            return nullptr;
        return srv;
    }

    // ---- overlay thread ----
    static LRESULT CALLBACK OverlayProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_CLOSE:
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    void overlayLoop()
    {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        const bool ok = createOverlay();
        {
            std::lock_guard<std::mutex> lock(m_);
            overlayReady_ = true;
        }
        cv_.notify_all();
        if (!ok)
            return;

        bool quit = false;
        while (!quit) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT)
                    quit = true;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (quit || !running_)
                break;
            if (!trackTarget()) {
                Sleep(15);
                continue;
            }
            const bool show = interp_.load();
            if (!show) { // passthrough: the real window is visible, nothing to draw
                if (IsWindowVisible(overlayHwnd_))
                    ShowWindow(overlayHwnd_, SW_HIDE);
                Sleep(15);
                continue;
            }
            WaitForSingleObjectEx(frameWait_, 100, TRUE);
            renderFrame(Now() + refreshInterval());
        }
        destroyOverlay();
    }

    bool createOverlay()
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = &EngineWin::OverlayProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"SixtyFPSOverlay";
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        // Click-through (LAYERED + TRANSPARENT), never activated, not in Alt-Tab, drawn only by
        // DirectComposition (NOREDIRECTIONBITMAP).
        const DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP;
        const RECT r = FrameBounds(target_);
        HWND h = CreateWindowExW(ex, wc.lpszClassName, L"60FPS overlay", WS_POPUP, r.left, r.top,
                                 std::max(1L, r.right - r.left), std::max(1L, r.bottom - r.top), nullptr, nullptr,
                                 wc.hInstance, nullptr);
        if (!h)
            return false;
        SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA);
        if (!options_.capturable)
            SetWindowDisplayAffinity(h, WDA_EXCLUDEFROMCAPTURE); // Windows 10 2004+; ignored before

        ComPtr<IDXGIDevice> dxgiDevice;
        device_.As(&dxgiDevice);
        ComPtr<IDXGIAdapter> adapter;
        dxgiDevice->GetAdapter(&adapter);
        ComPtr<IDXGIFactory2> factory;
        adapter->GetParent(IID_PPV_ARGS(&factory));

        swapW_ = std::max(1L, r.right - r.left);
        swapH_ = std::max(1L, r.bottom - r.top);
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = swapW_;
        sd.Height = swapH_;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        if (FAILED(factory->CreateSwapChainForComposition(device_.Get(), &sd, nullptr, &swap_))) {
            DestroyWindow(h);
            return false;
        }
        ComPtr<IDXGISwapChain2> swap2;
        if (SUCCEEDED(swap_.As(&swap2))) {
            swap2->SetMaximumFrameLatency(1);
            frameWait_ = swap2->GetFrameLatencyWaitableObject();
        }
        if (FAILED(DCompositionCreateDevice(dxgiDevice.Get(), IID_PPV_ARGS(&dcomp_))) ||
            FAILED(dcomp_->CreateTargetForHwnd(h, TRUE, &dcompTarget_)) || FAILED(dcomp_->CreateVisual(&dcompVisual_))) {
            DestroyWindow(h);
            return false;
        }
        dcompVisual_->SetContent(swap_.Get());
        dcompTarget_->SetRoot(dcompVisual_.Get());
        dcomp_->Commit();
        overlayHwnd_ = h;
        return true;
    }

    void destroyOverlay()
    {
        backRTV_.Reset();
        dcompVisual_.Reset();
        dcompTarget_.Reset();
        dcomp_.Reset();
        if (frameWait_) {
            CloseHandle(frameWait_);
            frameWait_ = nullptr;
        }
        swap_.Reset();
        if (overlayHwnd_ && IsWindow(overlayHwnd_))
            DestroyWindow(overlayHwnd_);
    }

    double refreshInterval()
    {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        HMONITOR mon = MonitorFromWindow(overlayHwnd_, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
            dm.dmDisplayFrequency > 1)
            return 1.0 / dm.dmDisplayFrequency;
        return 1.0 / 60;
    }

    // Keep the overlay exactly over the target and directly above it in z-order, so other
    // windows that overlap the player also overlap the overlay. Returns whether it should draw.
    bool trackTarget()
    {
        HWND t = target_;
        if (!IsWindow(t)) {
            PostMessageW(msgWnd_, kMsgTargetClosed, 0, 0);
            setVisible(false);
            return false;
        }
        const bool vis = IsWindowVisible(t) && !IsIconic(t) && !IsCloaked(t);
        if (!vis) {
            if (IsWindowVisible(overlayHwnd_))
                ShowWindow(overlayHwnd_, SW_HIDE);
            setVisible(false);
            return false;
        }
        setVisible(true);
        const RECT r = FrameBounds(t);
        const int w = std::max(1L, r.right - r.left), h = std::max(1L, r.bottom - r.top);
        if (w != swapW_ || h != swapH_)
            resizeSwapChain(w, h);

        // Directly above the target: insert after the window that is currently above it.
        HWND above = GetWindow(t, GW_HWNDPREV);
        RECT cur;
        GetWindowRect(overlayHwnd_, &cur);
        const bool moved = cur.left != r.left || cur.top != r.top || cur.right - cur.left != w || cur.bottom - cur.top != h;
        if (above != overlayHwnd_ || moved || !IsWindowVisible(overlayHwnd_)) {
            const bool targetTopmost = (GetWindowLongPtrW(t, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
            UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW;
            HWND insertAfter = above; // "insert after X" = place directly below X, i.e. just above the target
            if (above == overlayHwnd_)
                flags |= SWP_NOZORDER; // already in place; only moving/resizing
            else if (!above)
                insertAfter = targetTopmost ? HWND_TOPMOST : HWND_TOP;
            else if (!targetTopmost && (GetWindowLongPtrW(above, GWL_EXSTYLE) & WS_EX_TOPMOST))
                insertAfter = HWND_TOP; // top of the normal band, still below every topmost window
            // (HWND_TOP is 0, so the z-order decision lives in `flags`, not in insertAfter's value.)
            SetWindowPos(overlayHwnd_, insertAfter, r.left, r.top, w, h, flags);
        }
        return true;
    }

    void setVisible(bool v)
    {
        std::lock_guard<std::mutex> lock(m_);
        visible_ = v;
    }

    void resizeSwapChain(int w, int h)
    {
        std::lock_guard<std::mutex> lock(ctxM_);
        backRTV_.Reset();
        ctx_->OMSetRenderTargets(0, nullptr, nullptr);
        ctx_->Flush();
        if (SUCCEEDED(swap_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))) {
            swapW_ = w;
            swapH_ = h;
        }
    }

    void renderFrame(double displayTime)
    {
        FramePtr a, b;
        std::shared_ptr<Flow> flow;
        float t = 0;
        {
            std::lock_guard<std::mutex> lock(m_);
            while (ready_.size() >= 2 && ready_[1]->start <= displayTime)
                ready_.pop_front();
            if (ready_.empty())
                return;
            const PairPtr& p = ready_.front();
            a = p->a;
            b = p->b;
            flow = p->flow;
            t = p->start <= 0 ? 1.0f : (float)PairPhase(displayTime, p->start, p->interval);
            if (!flow) {
                a = b;
                t = 0;
            }
        }

        {
            std::lock_guard<std::mutex> lock(ctxM_);
            if (!backRTV_) {
                ComPtr<ID3D11Texture2D> back;
                if (FAILED(swap_->GetBuffer(0, IID_PPV_ARGS(&back))) ||
                    FAILED(device_->CreateRenderTargetView(back.Get(), nullptr, &backRTV_)))
                    return;
            }
            BlendParams p{};
            p.t = t;
            p.mode = flow ? 1 : 0;
            p.invFlowSize[0] = 1.0f / fw_;
            p.invFlowSize[1] = 1.0f / fh_;
            ctx_->UpdateSubresource(cbRender_.Get(), 0, nullptr, &p, 0, 0);
            D3D11_VIEWPORT vp{0, 0, (float)swapW_, (float)swapH_, 0, 1};
            ctx_->RSSetViewports(1, &vp);
            ID3D11RenderTargetView* rtv = backRTV_.Get();
            ctx_->OMSetRenderTargets(1, &rtv, nullptr);
            ctx_->IASetInputLayout(nullptr);
            ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx_->VSSetShader(vs_.Get(), nullptr, 0);
            ctx_->PSSetShader(interpPs_.Get(), nullptr, 0);
            ID3D11ShaderResourceView* srvs[4] = {a->srv.Get(), b->srv.Get(), flow ? flow->flow.Get() : nullptr,
                                                 flow ? flow->mask.Get() : nullptr};
            ctx_->PSSetShaderResources(0, 4, srvs);
            ID3D11SamplerState* s = sampler_.Get();
            ctx_->PSSetSamplers(0, 1, &s);
            ID3D11Buffer* cb = cbRender_.Get();
            ctx_->PSSetConstantBuffers(0, 1, &cb);
            ctx_->Draw(3, 0);
            ID3D11ShaderResourceView* none[4] = {};
            ctx_->PSSetShaderResources(0, 4, none);
            maybeDumpLocked();
        }
        swap_->Present(1, 0);

        std::lock_guard<std::mutex> lock(m_);
        outFrames_++;
        if (b.get() != lastB_ || t != lastT_)
            distinct_++;
        lastB_ = b.get();
        lastT_ = t;
    }

    // Debug: write the back buffer as a 24-bit BMP (12 frames after dumpFrames()).
    void maybeDumpLocked()
    {
        std::string dir;
        int index;
        {
            std::lock_guard<std::mutex> lock(m_);
            if (dumpLeft_ <= 0)
                return;
            dir = dumpDir_;
            index = 12 - dumpLeft_--;
        }
        ComPtr<ID3D11Texture2D> back, staging;
        swap_->GetBuffer(0, IID_PPV_ARGS(&back));
        D3D11_TEXTURE2D_DESC td;
        back->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging)))
            return;
        ctx_->CopyResource(staging.Get(), back.Get());
        D3D11_MAPPED_SUBRESOURCE map;
        if (FAILED(ctx_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)))
            return;
        const int w = td.Width, h = td.Height, stride = (w * 3 + 3) & ~3;
        char name[32];
        std::snprintf(name, sizeof(name), "\\frame%02d.bmp", index);
        FILE* f = _wfopen(Wide(dir + name).c_str(), L"wb");
        if (f) {
            BITMAPFILEHEADER fh{};
            BITMAPINFOHEADER ih{};
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof(fh) + sizeof(ih);
            fh.bfSize = fh.bfOffBits + stride * h;
            ih.biSize = sizeof(ih);
            ih.biWidth = w;
            ih.biHeight = -h; // top-down
            ih.biPlanes = 1;
            ih.biBitCount = 24;
            fwrite(&fh, sizeof(fh), 1, f);
            fwrite(&ih, sizeof(ih), 1, f);
            std::vector<uint8_t> row(stride, 0);
            for (int y = 0; y < h; y++) {
                const uint8_t* src = (const uint8_t*)map.pData + (size_t)y * map.RowPitch;
                for (int x = 0; x < w; x++) { // BGRA -> BGR
                    row[3 * x + 0] = src[4 * x + 0];
                    row[3 * x + 1] = src[4 * x + 1];
                    row[3 * x + 2] = src[4 * x + 2];
                }
                fwrite(row.data(), 1, stride, f);
            }
            fclose(f);
        }
        ctx_->Unmap(staging.Get(), 0);
    }

    // State
    HWND msgWnd_ = nullptr;
    HWND target_ = nullptr;
    WindowInfo info_;
    EngineOptions options_;
    std::string motionNote_;
    std::function<void()> onClosed_;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> ctx_;
    std::mutex ctxM_; // immediate context: capture + overlay threads
    wgd::Direct3D11::IDirect3DDevice winrtDevice_{nullptr};
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> interpPs_, downPs_;
    ComPtr<ID3D11SamplerState> sampler_;
    ComPtr<ID3D11Buffer> cbRender_, cbCapture_;
    ComPtr<ID3D11Texture2D> smallRT_, smallStaging_;
    ComPtr<ID3D11RenderTargetView> smallRTV_;
    int fw_ = 480, fh_ = 288;

    wgc::GraphicsCaptureItem item_{nullptr};
    wgc::Direct3D11CaptureFramePool pool_{nullptr};
    wgc::GraphicsCaptureSession session_{nullptr};
    winrt::Windows::Graphics::SizeInt32 poolSize_{};
    winrt::event_token frameToken_{}, closedToken_{};

    std::unique_ptr<FlowNet> flowNet_;

    HWND overlayHwnd_ = nullptr;
    ComPtr<IDXGISwapChain1> swap_;
    HANDLE frameWait_ = nullptr;
    ComPtr<ID3D11RenderTargetView> backRTV_;
    ComPtr<IDCompositionDevice> dcomp_;
    ComPtr<IDCompositionTarget> dcompTarget_;
    ComPtr<IDCompositionVisual> dcompVisual_;
    int swapW_ = 0, swapH_ = 0;

    // Shared (m_)
    std::mutex m_;
    std::condition_variable cv_;
    std::atomic<bool> running_{false};
    std::atomic<bool> interp_{true};
    bool overlayReady_ = false;
    bool visible_ = false;
    FramePacer pacer_;
    FramePtr prev_;
    PairPtr pending_;
    std::deque<PairPtr> ready_;
    int srcFrames_ = 0, outFrames_ = 0, distinct_ = 0, flows_ = 0, dropped_ = 0, late_ = 0;
    double flowMs_ = 0;
    const void* lastB_ = nullptr;
    float lastT_ = -1;
    std::string dumpDir_;
    int dumpLeft_ = 0;

    std::thread motionThread_, overlayThread_;
};

std::unique_ptr<Engine> Engine::Create()
{
    return std::make_unique<EngineWin>();
}

} // namespace sixtyfps
