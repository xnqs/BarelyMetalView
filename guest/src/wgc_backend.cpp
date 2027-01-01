#include "wgc_backend.hpp"
#include "com_ptr.hpp"

#include <dxgi.h>
#include <eventtoken.h>
#include <hstring.h>
#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace bmv::guest {

/*
 * External-linkage namespace for WinRT COM vtable interfaces.
 * CRITICAL: Must NOT be inside an anonymous namespace, or GCC -O3 devirtualization
 * sees zero derived classes in this TU and replaces virtual COM calls with __cxa_pure_virtual!
 */
namespace wgc_abi {

struct WgcSizeInt32 {
    int32_t Width;
    int32_t Height;
};

struct WgcTimeSpan {
    int64_t Duration;
};

struct IWinRtClosable : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

struct IWinRtDirect3DDevice : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Trim() = 0;
};

struct IWinRtDirect3DSurface : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Description(void *value) = 0;
};

struct IDirect3DDxgiInterfaceAccess : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID iid, void **object) = 0;
};

struct IWinRtGraphicsCaptureItem;
struct IWinRtDirect3D11CaptureFramePool;

struct IFrameArrivedHandler : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(IWinRtDirect3D11CaptureFramePool *sender,
                                             IInspectable *args) = 0;
};

struct IItemClosedHandler : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(IWinRtGraphicsCaptureItem *sender,
                                             IInspectable *args) = 0;
};

struct IWinRtGraphicsCaptureItemInterop : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateForWindow(HWND window, REFIID iid, void **result) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateForMonitor(HMONITOR monitor, REFIID iid, void **result) = 0;
};

struct IWinRtGraphicsCaptureItem : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_DisplayName(HSTRING *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Size(WgcSizeInt32 *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_Closed(IItemClosedHandler *handler,
                                                 EventRegistrationToken *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_Closed(EventRegistrationToken token) = 0;
};

struct IWinRtDirect3D11CaptureFrame : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Surface(IWinRtDirect3DSurface **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_SystemRelativeTime(WgcTimeSpan *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ContentSize(WgcSizeInt32 *value) = 0;
};

struct IWinRtGraphicsCaptureSession : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE StartCapture() = 0;
};

struct IWinRtGraphicsCaptureSession2 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_IsCursorCaptureEnabled(unsigned char *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsCursorCaptureEnabled(unsigned char value) = 0;
};

struct IWinRtGraphicsCaptureSession3 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_IsBorderRequired(unsigned char *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsBorderRequired(unsigned char value) = 0;
};

struct IWinRtGraphicsCaptureSessionStatics : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE IsSupported(unsigned char *result) = 0;
};

struct IWinRtDirect3D11CaptureFramePool : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Recreate(IWinRtDirect3DDevice *device,
                                               int32_t pixel_format,
                                               int32_t number_of_buffers,
                                               WgcSizeInt32 size) = 0;
    virtual HRESULT STDMETHODCALLTYPE TryGetNextFrame(IWinRtDirect3D11CaptureFrame **result) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_FrameArrived(IFrameArrivedHandler *handler,
                                                       EventRegistrationToken *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_FrameArrived(EventRegistrationToken token) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateCaptureSession(
        IWinRtGraphicsCaptureItem *item,
        IWinRtGraphicsCaptureSession **result) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_DispatcherQueue(IInspectable **value) = 0;
};

struct IWinRtDirect3D11CaptureFramePoolStatics2 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE CreateFreeThreaded(
        IWinRtDirect3DDevice *device,
        int32_t pixel_format,
        int32_t number_of_buffers,
        WgcSizeInt32 size,
        IWinRtDirect3D11CaptureFramePool **result) = 0;
};

} /* namespace wgc_abi */

namespace {

using namespace wgc_abi;

template <typename Fn>
Fn load_proc(HMODULE mod, const char *name) noexcept {
    if (mod == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<Fn>(reinterpret_cast<uintptr_t>(GetProcAddress(mod, name)));
}

constexpr int32_t kDirectXPixelFormatB8G8R8A8UIntNormalized = 87;

/* {94EA2B94-E9CC-49E0-C0FF-EE64CA8F5B90} IAgileObject */
constexpr GUID kIidIAgileObject = {
    0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}
};

/* {30D5A829-7FA4-4026-83BB-D75BAE4EA99E} Windows.Foundation.IClosable */
constexpr GUID kIidIClosable = {
    0x30d5a829, 0x7fa4, 0x4026, {0x83, 0xbb, 0xd7, 0x5b, 0xae, 0x4e, 0xa9, 0x9e}
};

/* {A37624AB-8D5F-4650-9D3E-9EAE3D9BC670} Windows.Graphics.DirectX.Direct3D11.IDirect3DDevice */
constexpr GUID kIidIDirect3DDevice = {
    0xa37624ab, 0x8d5f, 0x4650, {0x9d, 0x3e, 0x9e, 0xae, 0x3d, 0x9b, 0xc6, 0x70}
};

/* {A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1} IDirect3DDxgiInterfaceAccess */
constexpr GUID kIidIDirect3DDxgiInterfaceAccess = {
    0xa9b3d012, 0x3df2, 0x4ee3, {0xb8, 0xd1, 0x86, 0x95, 0xf4, 0x57, 0xd3, 0xc1}
};

/* {3628E81B-3CAC-4C60-B7F4-23CE0E0C3356} IGraphicsCaptureItemInterop */
constexpr GUID kIidIGraphicsCaptureItemInterop = {
    0x3628e81b, 0x3cac, 0x4c60, {0xb7, 0xf4, 0x23, 0xce, 0x0e, 0x0c, 0x33, 0x56}
};

/* {79C3F95B-31F7-4EC2-A464-632EF5D30760} IGraphicsCaptureItem */
constexpr GUID kIidIGraphicsCaptureItem = {
    0x79c3f95b, 0x31f7, 0x4ec2, {0xa4, 0x64, 0x63, 0x2e, 0xf5, 0xd3, 0x07, 0x60}
};

/* {589B103F-6BBC-5DF5-A991-02E28B3B66D5} IDirect3D11CaptureFramePoolStatics2 */
constexpr GUID kIidIDirect3D11CaptureFramePoolStatics2 = {
    0x589b103f, 0x6bbc, 0x5df5, {0xa9, 0x91, 0x02, 0xe2, 0x8b, 0x3b, 0x66, 0xd5}
};

/* {2224A540-5974-49AA-B232-0882536F4CB5} IGraphicsCaptureSessionStatics */
constexpr GUID kIidIGraphicsCaptureSessionStatics = {
    0x2224a540, 0x5974, 0x49aa, {0xb2, 0x32, 0x08, 0x82, 0x53, 0x6f, 0x4c, 0xb5}
};

/* {2C39AE40-7D2E-5044-804E-8B6799D4CF9E} IGraphicsCaptureSession2 */
constexpr GUID kIidIGraphicsCaptureSession2 = {
    0x2c39ae40, 0x7d2e, 0x5044, {0x80, 0x4e, 0x8b, 0x67, 0x99, 0xd4, 0xcf, 0x9e}
};

/* {F2CDD966-22AE-5EA1-9596-3A289344C3BE} IGraphicsCaptureSession3 */
constexpr GUID kIidIGraphicsCaptureSession3 = {
    0xf2cdd966, 0x22ae, 0x5ea1, {0x95, 0x96, 0x3a, 0x28, 0x93, 0x44, 0xc3, 0xbe}
};

/* {51A947F7-79CF-5A3E-A3A5-1289CFA6DFE8} ITypedEventHandler<Direct3D11CaptureFramePool*, IInspectable*> */
constexpr GUID kIidFrameArrivedHandler = {
    0x51a947f7, 0x79cf, 0x5a3e, {0xa3, 0xa5, 0x12, 0x89, 0xcf, 0xa6, 0xdf, 0xe8}
};

/* {E9C610C0-A68C-5BD9-8021-8589346EEEE2} ITypedEventHandler<GraphicsCaptureItem*, IInspectable*> */
constexpr GUID kIidItemClosedHandler = {
    0xe9c610c0, 0xa68c, 0x5bd9, {0x80, 0x21, 0x85, 0x89, 0x34, 0x6e, 0xee, 0xe2}
};

using PfnRoInitialize = HRESULT(WINAPI *)(RO_INIT_TYPE);
using PfnRoUninitialize = void(WINAPI *)();
using PfnRoGetActivationFactory = HRESULT(WINAPI *)(HSTRING, REFIID, void **);
using PfnWindowsCreateStringReference =
    HRESULT(WINAPI *)(PCWSTR, UINT32, HSTRING_HEADER *, HSTRING *);
using PfnCreateDirect3D11DeviceFromDXGIDevice = HRESULT(WINAPI *)(IDXGIDevice *, IInspectable **);

struct WinRtRuntime {
    HMODULE                                 combase = nullptr;
    HMODULE                                 d3d11   = nullptr;
    PfnRoInitialize                         ro_init = nullptr;
    PfnRoUninitialize                       ro_uninit = nullptr;
    PfnRoGetActivationFactory               ro_get_factory = nullptr;
    PfnWindowsCreateStringReference         create_str_ref = nullptr;
    PfnCreateDirect3D11DeviceFromDXGIDevice create_d3d11_device = nullptr;

    bool load() noexcept {
        if (ro_get_factory != nullptr) {
            return true;
        }
        combase = LoadLibraryW(L"combase.dll");
        if (combase == nullptr) {
            return false;
        }
        d3d11 = GetModuleHandleW(L"d3d11.dll");
        if (d3d11 == nullptr) {
            d3d11 = LoadLibraryW(L"d3d11.dll");
        }
        if (d3d11 == nullptr) {
            return false;
        }

        ro_init             = load_proc<PfnRoInitialize>(combase, "RoInitialize");
        ro_uninit           = load_proc<PfnRoUninitialize>(combase, "RoUninitialize");
        ro_get_factory      = load_proc<PfnRoGetActivationFactory>(combase, "RoGetActivationFactory");
        create_str_ref      = load_proc<PfnWindowsCreateStringReference>(combase, "WindowsCreateStringReference");
        create_d3d11_device = load_proc<PfnCreateDirect3D11DeviceFromDXGIDevice>(
            d3d11, "CreateDirect3D11DeviceFromDXGIDevice");

        return ro_init != nullptr && ro_get_factory != nullptr &&
               create_str_ref != nullptr && create_d3d11_device != nullptr;
    }
};

WinRtRuntime &winrt() noexcept {
    static WinRtRuntime rt;
    return rt;
}

class HStringRef {
public:
    explicit HStringRef(const wchar_t *str) noexcept {
        if (str != nullptr && winrt().create_str_ref != nullptr) {
            const UINT32 len = static_cast<UINT32>(std::wcslen(str));
            (void)winrt().create_str_ref(str, len, &header_, &hstr_);
        }
    }
    HSTRING get() const noexcept { return hstr_; }

private:
    HSTRING_HEADER header_{};
    HSTRING        hstr_ = nullptr;
};

/* Agile COM event handler for Direct3D11CaptureFramePool::FrameArrived */
class FrameArrivedHandler final : public IFrameArrivedHandler {
public:
    explicit FrameArrivedHandler(HANDLE evt) noexcept : event_(evt) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, kIidFrameArrivedHandler) ||
            IsEqualIID(riid, kIidIAgileObject)) {
            *ppv = static_cast<IFrameArrivedHandler *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ref_count_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = ref_count_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (next == 0u) {
            delete this;
        }
        return next;
    }

    HRESULT STDMETHODCALLTYPE Invoke(IWinRtDirect3D11CaptureFramePool * /*sender*/,
                                     IInspectable * /*args*/) override {
        if (event_ != nullptr) {
            SetEvent(event_);
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_count_{1u};
    HANDLE             event_ = nullptr;
};

/* Agile COM event handler for GraphicsCaptureItem::Closed */
class ItemClosedHandler final : public IItemClosedHandler {
public:
    ItemClosedHandler(std::atomic<bool> *closed_flag, HANDLE evt) noexcept
        : closed_(closed_flag), event_(evt) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, kIidItemClosedHandler) ||
            IsEqualIID(riid, kIidIAgileObject)) {
            *ppv = static_cast<IItemClosedHandler *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ref_count_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = ref_count_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (next == 0u) {
            delete this;
        }
        return next;
    }

    HRESULT STDMETHODCALLTYPE Invoke(IWinRtGraphicsCaptureItem * /*sender*/,
                                     IInspectable * /*args*/) override {
        if (closed_ != nullptr) {
            closed_->store(true, std::memory_order_release);
        }
        if (event_ != nullptr) {
            SetEvent(event_);
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_count_{1u};
    std::atomic<bool> *closed_ = nullptr;
    HANDLE             event_  = nullptr;
};

void close_winrt_object(IInspectable *obj) noexcept {
    if (obj == nullptr) {
        return;
    }
    ComPtr<IWinRtClosable> closable;
    if (SUCCEEDED(obj->QueryInterface(kIidIClosable, closable.put_void())) && closable) {
        closable->Close();
    }
}

} /* namespace */

struct WgcBackend::Impl {
    bool                                     ro_inited        = false;
    uint32_t                                 width            = 0;
    uint32_t                                 height           = 0;
    HANDLE                                   frame_event      = nullptr;
    std::atomic<bool>                        item_closed{false};
    EventRegistrationToken                   frame_token{};
    EventRegistrationToken                   closed_token{};
    bool                                     has_frame_token  = false;
    bool                                     has_closed_token = false;
    ComPtr<IWinRtDirect3DDevice>             winrt_device;
    ComPtr<IWinRtGraphicsCaptureItem>        item;
    ComPtr<IWinRtDirect3D11CaptureFramePool> frame_pool;
    ComPtr<IWinRtGraphicsCaptureSession>     session;
};

WgcBackend::WgcBackend() : impl_(new Impl()) {}

WgcBackend::~WgcBackend() {
    shutdown();
    delete impl_;
    impl_ = nullptr;
}

bool WgcBackend::is_initialized() const noexcept {
    return impl_ != nullptr && static_cast<bool>(impl_->session) &&
           static_cast<bool>(impl_->frame_pool);
}

void WgcBackend::shutdown() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    if (impl_->frame_pool && impl_->has_frame_token) {
        impl_->frame_pool->remove_FrameArrived(impl_->frame_token);
        impl_->has_frame_token = false;
    }
    if (impl_->item && impl_->has_closed_token) {
        impl_->item->remove_Closed(impl_->closed_token);
        impl_->has_closed_token = false;
    }

    close_winrt_object(impl_->session.get());
    close_winrt_object(impl_->frame_pool.get());

    impl_->session.reset();
    impl_->frame_pool.reset();
    impl_->item.reset();
    impl_->winrt_device.reset();

    if (impl_->frame_event != nullptr) {
        CloseHandle(impl_->frame_event);
        impl_->frame_event = nullptr;
    }
    if (impl_->ro_inited && winrt().ro_uninit != nullptr) {
        winrt().ro_uninit();
        impl_->ro_inited = false;
    }
    impl_->item_closed.store(false, std::memory_order_release);
    impl_->width  = 0;
    impl_->height = 0;
}

bool WgcBackend::initialize(ID3D11Device *device,
                            HMONITOR monitor,
                            bool enable_cursor,
                            uint32_t &out_width,
                            uint32_t &out_height) {
    shutdown();
    if (device == nullptr || monitor == nullptr) {
        return false;
    }

    if (!winrt().load()) {
        std::fprintf(stderr, "[bmv-guest] WGC unavailable: failed to resolve WinRT runtime exports\n");
        return false;
    }

    const HRESULT ro_hr = winrt().ro_init(RO_INIT_MULTITHREADED);
    if (SUCCEEDED(ro_hr)) {
        impl_->ro_inited = true;
    } else if (ro_hr != RPC_E_CHANGED_MODE) {
        std::fprintf(stderr, "[bmv-guest] WGC RoInitialize failed: 0x%08lx\n",
                     static_cast<unsigned long>(ro_hr));
        return false;
    }

    /* Check GraphicsCaptureSession::IsSupported() */
    {
        HStringRef sess_class(L"Windows.Graphics.Capture.GraphicsCaptureSession");
        ComPtr<IWinRtGraphicsCaptureSessionStatics> sess_statics;
        const HRESULT hr = winrt().ro_get_factory(
            sess_class.get(), kIidIGraphicsCaptureSessionStatics, sess_statics.put_void());
        if (FAILED(hr) || !sess_statics) {
            std::fprintf(stderr, "[bmv-guest] WGC GraphicsCaptureSession unavailable: 0x%08lx\n",
                         static_cast<unsigned long>(hr));
            shutdown();
            return false;
        }
        unsigned char supported = 0;
        if (FAILED(sess_statics->IsSupported(&supported)) || supported == 0) {
            std::fprintf(stderr, "[bmv-guest] WGC GraphicsCaptureSession::IsSupported() == false\n");
            shutdown();
            return false;
        }
    }

    /* Wrap our D3D11 device as a WinRT IDirect3DDevice */
    ComPtr<IDXGIDevice> dxgi_dev;
    HRESULT hr = device->QueryInterface(__uuidof(IDXGIDevice), dxgi_dev.put_void());
    if (FAILED(hr) || !dxgi_dev) {
        shutdown();
        return false;
    }
    ComPtr<IInspectable> d3d_inspectable;
    hr = winrt().create_d3d11_device(dxgi_dev.get(), d3d_inspectable.put());
    if (FAILED(hr) || !d3d_inspectable) {
        std::fprintf(stderr, "[bmv-guest] WGC CreateDirect3D11DeviceFromDXGIDevice failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        shutdown();
        return false;
    }
    hr = d3d_inspectable->QueryInterface(kIidIDirect3DDevice, impl_->winrt_device.put_void());
    if (FAILED(hr) || !impl_->winrt_device) {
        shutdown();
        return false;
    }

    /* Create GraphicsCaptureItem for the target HMONITOR */
    {
        HStringRef item_class(L"Windows.Graphics.Capture.GraphicsCaptureItem");
        ComPtr<IWinRtGraphicsCaptureItemInterop> interop;
        hr = winrt().ro_get_factory(
            item_class.get(), kIidIGraphicsCaptureItemInterop, interop.put_void());
        if (FAILED(hr) || !interop) {
            std::fprintf(stderr, "[bmv-guest] WGC IGraphicsCaptureItemInterop failed: 0x%08lx\n",
                         static_cast<unsigned long>(hr));
            shutdown();
            return false;
        }
        hr = interop->CreateForMonitor(monitor, kIidIGraphicsCaptureItem, impl_->item.put_void());
        if (FAILED(hr) || !impl_->item) {
            std::fprintf(stderr, "[bmv-guest] WGC CreateForMonitor failed: 0x%08lx\n",
                         static_cast<unsigned long>(hr));
            shutdown();
            return false;
        }
    }

    WgcSizeInt32 item_size{};
    hr = impl_->item->get_Size(&item_size);
    if (FAILED(hr) || item_size.Width <= 0 || item_size.Height <= 0) {
        std::fprintf(stderr, "[bmv-guest] WGC item returned invalid size (%dx%d)\n",
                     item_size.Width, item_size.Height);
        shutdown();
        return false;
    }

    impl_->width  = static_cast<uint32_t>(item_size.Width);
    impl_->height = static_cast<uint32_t>(item_size.Height);

    /* Create free-threaded 2-buffer frame pool (no DispatcherQueue needed) */
    {
        HStringRef pool_class(L"Windows.Graphics.Capture.Direct3D11CaptureFramePool");
        ComPtr<IWinRtDirect3D11CaptureFramePoolStatics2> pool_statics2;
        hr = winrt().ro_get_factory(
            pool_class.get(),
            kIidIDirect3D11CaptureFramePoolStatics2,
            pool_statics2.put_void());
        if (FAILED(hr) || !pool_statics2) {
            std::fprintf(stderr, "[bmv-guest] WGC IDirect3D11CaptureFramePoolStatics2 unavailable: 0x%08lx\n",
                         static_cast<unsigned long>(hr));
            shutdown();
            return false;
        }
        hr = pool_statics2->CreateFreeThreaded(
            impl_->winrt_device.get(),
            kDirectXPixelFormatB8G8R8A8UIntNormalized,
            2,
            item_size,
            impl_->frame_pool.put());
        if (FAILED(hr) || !impl_->frame_pool) {
            std::fprintf(stderr, "[bmv-guest] WGC CreateFreeThreaded failed: 0x%08lx\n",
                         static_cast<unsigned long>(hr));
            shutdown();
            return false;
        }
    }

    impl_->frame_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (impl_->frame_event == nullptr) {
        shutdown();
        return false;
    }
    impl_->item_closed.store(false, std::memory_order_release);

    {
        ComPtr<IFrameArrivedHandler> arrived_cb(new FrameArrivedHandler(impl_->frame_event));
        hr = impl_->frame_pool->add_FrameArrived(arrived_cb.get(), &impl_->frame_token);
        if (FAILED(hr)) {
            std::fprintf(stderr, "[bmv-guest] WGC add_FrameArrived failed: 0x%08lx\n",
                         static_cast<unsigned long>(hr));
            shutdown();
            return false;
        }
        impl_->has_frame_token = true;
    }

    {
        ComPtr<IItemClosedHandler> closed_cb(
            new ItemClosedHandler(&impl_->item_closed, impl_->frame_event));
        if (SUCCEEDED(impl_->item->add_Closed(closed_cb.get(), &impl_->closed_token))) {
            impl_->has_closed_token = true;
        }
    }

    hr = impl_->frame_pool->CreateCaptureSession(impl_->item.get(), impl_->session.put());
    if (FAILED(hr) || !impl_->session) {
        std::fprintf(stderr, "[bmv-guest] WGC CreateCaptureSession failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        shutdown();
        return false;
    }

    /* Best-effort: remove Windows 11 yellow capture border */
    ComPtr<IWinRtGraphicsCaptureSession3> session3;
    if (SUCCEEDED(impl_->session->QueryInterface(
            kIidIGraphicsCaptureSession3, session3.put_void())) &&
        session3) {
        (void)session3->put_IsBorderRequired(0u);
    }

    /* Configure WGC's native cursor compositing */
    ComPtr<IWinRtGraphicsCaptureSession2> session2;
    if (SUCCEEDED(impl_->session->QueryInterface(
            kIidIGraphicsCaptureSession2, session2.put_void())) &&
        session2) {
        (void)session2->put_IsCursorCaptureEnabled(enable_cursor ? 1u : 0u);
    }

    hr = impl_->session->StartCapture();
    if (FAILED(hr)) {
        std::fprintf(stderr, "[bmv-guest] WGC StartCapture failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        shutdown();
        return false;
    }

    out_width  = impl_->width;
    out_height = impl_->height;
    return true;
}

WgcAcquireResult WgcBackend::acquire_to_texture(ID3D11DeviceContext *context,
                                                ID3D11Texture2D *dst_tex,
                                                uint32_t copy_width,
                                                uint32_t copy_height,
                                                uint32_t timeout_ms,
                                                uint64_t &out_timestamp_qpc) {
    if (!is_initialized() || context == nullptr || dst_tex == nullptr) {
        return WgcAcquireResult::AccessLost;
    }
    if (impl_->item_closed.load(std::memory_order_acquire)) {
        return WgcAcquireResult::AccessLost;
    }

    auto drain_latest_frame = [this](ComPtr<IWinRtDirect3D11CaptureFrame> &latest) -> bool {
        for (;;) {
            ComPtr<IWinRtDirect3D11CaptureFrame> next;
            const HRESULT hr = impl_->frame_pool->TryGetNextFrame(next.put());
            if (FAILED(hr)) {
                return false;
            }
            if (!next) {
                break;
            }
            if (latest) {
                close_winrt_object(latest.get());
            }
            latest = std::move(next);
        }
        return true;
    };

    ComPtr<IWinRtDirect3D11CaptureFrame> frame;
    if (!drain_latest_frame(frame)) {
        return WgcAcquireResult::AccessLost;
    }

    if (!frame) {
        const DWORD wait_rc = WaitForSingleObject(impl_->frame_event, timeout_ms);
        if (impl_->item_closed.load(std::memory_order_acquire)) {
            return WgcAcquireResult::AccessLost;
        }
        if (wait_rc == WAIT_TIMEOUT) {
            return WgcAcquireResult::Timeout;
        }
        if (wait_rc != WAIT_OBJECT_0) {
            return WgcAcquireResult::AccessLost;
        }
        if (!drain_latest_frame(frame)) {
            return WgcAcquireResult::AccessLost;
        }
        if (!frame) {
            return WgcAcquireResult::Timeout;
        }
    }

    /* Ensure the WGC frame is closed as soon as we finish copying out of its surface */
    struct FrameCloser {
        IWinRtDirect3D11CaptureFrame *f = nullptr;
        ~FrameCloser() { close_winrt_object(f); }
    } closer{frame.get()};

    WgcSizeInt32 sz{};
    if (FAILED(frame->get_ContentSize(&sz)) ||
        sz.Width <= 0 || sz.Height <= 0 ||
        static_cast<uint32_t>(sz.Width) != impl_->width ||
        static_cast<uint32_t>(sz.Height) != impl_->height) {
        return WgcAcquireResult::AccessLost;
    }

    ComPtr<IWinRtDirect3DSurface> surface;
    if (FAILED(frame->get_Surface(surface.put())) || !surface) {
        return WgcAcquireResult::Timeout;
    }

    ComPtr<IDirect3DDxgiInterfaceAccess> access;
    if (FAILED(surface->QueryInterface(kIidIDirect3DDxgiInterfaceAccess, access.put_void())) ||
        !access) {
        return WgcAcquireResult::AccessLost;
    }

    ComPtr<ID3D11Texture2D> src_tex;
    if (FAILED(access->GetInterface(__uuidof(ID3D11Texture2D), src_tex.put_void())) || !src_tex) {
        return WgcAcquireResult::AccessLost;
    }

    D3D11_BOX box{};
    box.left   = 0;
    box.top    = 0;
    box.front  = 0;
    box.right  = copy_width;
    box.bottom = copy_height;
    box.back   = 1;
    context->CopySubresourceRegion(dst_tex, 0, 0, 0, 0, src_tex.get(), 0, &box);

    LARGE_INTEGER now_qpc{};
    QueryPerformanceCounter(&now_qpc);
    out_timestamp_qpc = static_cast<uint64_t>(now_qpc.QuadPart);
    return WgcAcquireResult::Ok;
}

} /* namespace bmv::guest */
