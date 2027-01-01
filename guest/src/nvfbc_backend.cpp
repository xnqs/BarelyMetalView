#include "nvfbc_backend.hpp"

#include <cstdio>
#include <cstring>

#ifdef BMV_HAVE_NVFBC_SDK
#include <NvFBC/nvFBC.h>
#include <NvFBC/nvFBCToSys.h>
#endif

namespace bmv::guest {

/*
 * External-linkage namespace for NvFBC64.dll ABI definitions.
 * CRITICAL: Must NOT be inside an anonymous namespace, or GCC -O3 devirtualization
 * replaces INvFBCToSys_v4 virtual calls with __cxa_pure_virtual!
 */
namespace nvfbc_abi {

#ifndef BMV_HAVE_NVFBC_SDK
/*
 * Built-in NVIDIA Capture SDK 7.1 (NVFBC_DLL_VERSION 0x71) ABI definitions for
 * zero-dependency dynamic loading of NvFBC64.dll. Pass -DBMV_NVFBC_SDK_DIR=...
 * to CMake to build directly against NVIDIA's official SDK headers instead.
 */
using NvU32 = uint32_t;
using NvU64 = uint64_t;
using NvS64 = int64_t;

constexpr NvU32 BMV_NVFBC_DLL_VERSION = 0x71u;
constexpr NvU32 BMV_NVFBC_TO_SYS      = 0x1205u;
constexpr NvU32 BMV_NVFBC_TO_SYS_VER  = 4u;

template <typename T>
constexpr NvU32 nvfbc_struct_version(NvU32 ver) noexcept {
    return static_cast<NvU32>(sizeof(T)) | (ver << 16u) | (BMV_NVFBC_DLL_VERSION << 24u);
}

enum NVFBCRESULT : int32_t {
    NVFBC_SUCCESS                       = 0,
    NVFBC_ERROR_GENERIC                 = -1,
    NVFBC_ERROR_INVALID_CALL            = -2,
    NVFBC_ERROR_INVALID_PARAM           = -3,
    NVFBC_ERROR_INVALID_PTR             = -4,
    NVFBC_ERROR_INVALID_ENUM            = -5,
    NVFBC_ERROR_INSUFFICIENT_PRIVILEGES = -6,
    NVFBC_ERROR_MAX_CLIENTS_REACHED     = -7,
    NVFBC_ERROR_DRIVER_FAILURE          = -8,
    NVFBC_ERROR_UNSUPPORTED_PLATFORM    = -9,
    NVFBC_ERROR_OUT_OF_MEMORY           = -10,
    NVFBC_ERROR_PROTECTED_CONTENT       = -11,
    NVFBC_ERROR_INVALIDATED_SESSION     = -12,
    NVFBC_ERROR_DYNAMIC_DISABLE         = -13,
    NVFBC_ERROR_INVALID_LICENSE         = -14,
    NVFBC_ERROR_TIMEOUT                 = -15,
};

enum NVFBCToSysBufferFormat : NvU32 {
    NVFBC_TOSYS_ARGB = 0u,
    NVFBC_TOSYS_RGB  = 1u,
};

enum NVFBCToSysGrabMode : NvU32 {
    NVFBC_TOSYS_SOURCEMODE_FULL = 0u,
};

constexpr NvU32 NVFBC_TOSYS_NOFLAGS           = 0x0u;
constexpr NvU32 NVFBC_TOSYS_NOWAIT            = 0x1u;
constexpr NvU32 NVFBC_TOSYS_WAIT_WITH_TIMEOUT = 0x10u;

struct NvFBCStatusEx {
    NvU32 dwVersion;
    NvU32 bIsCapturePossible : 1;
    NvU32 bCurrentlyCapturing : 1;
    NvU32 bCanCreateNow : 1;
    NvU32 bSupportMultiHead : 1;
    NvU32 bSupportConfigurableDiffMap : 1;
    NvU32 bReservedBits : 27;
    NvU32 dwNvFBCVersion;
    NvU32 dwAdapterIdx;
    void *pPrivateData;
    NvU32 dwPrivateDataSize;
    NvU32 dwReserved[59];
    void *pReserved[31];
};

struct NvFBCCreateParams {
    NvU32 dwVersion;
    NvU32 dwInterfaceType;
    NvU32 dwMaxDisplayWidth;
    NvU32 dwMaxDisplayHeight;
    void *pDevice;
    void *pPrivateData;
    NvU32 dwPrivateDataSize;
    NvU32 dwInterfaceVersion;
    void *pNvFBC;
    NvU32 dwAdapterIdx;
    NvU32 dwNvFBCVersion;
    void *cudaCtx;
    void *pPrivateData2;
    NvU32 dwPrivateData2Size;
    NvU32 dwReserved[55];
    void *pReserved[27];
};

struct NvFBCFrameGrabInfo {
    NvU32 dwWidth;
    NvU32 dwHeight;
    NvU32 dwBufferWidth;
    NvU32 dwReserved;
    NvU32 bOverlayActive;
    NvU32 bMustRecreate;
    NvU32 bFirstBuffer;
    NvU32 bHWMouseVisible;
    NvU32 bProtectedContent;
    NvU32 dwDriverInternalData;
    NvU64 ulTimeStamp;
    NvU32 bStereoOn;
    NvU32 bIGPUCapture;
    NvU32 dwSourcePID;
    NvU32 dwReserved1[23];
    void *pReserved2[8];
};

struct NVFBC_TOSYS_SETUP_PARAMS {
    NvU32  dwVersion;
    NvU32  bWithHWCursor : 1;
    NvU32  bDiffMap : 1;
    NvU32  bEnableSeparateCursorCapture : 1;
    NvU32  bHDRRequest : 1;
    NvU32  bReservedBits : 28;
    NvU32  eMode;
    NvU32  eDiffMapBlockSize;
    void **ppBuffer;
    void **ppDiffMap;
    void  *hCursorCaptureEvent;
    NvU32  dwReserved[60];
    void  *pReserved[29];
};

struct NVFBC_TOSYS_GRAB_FRAME_PARAMS {
    NvU32               dwVersion;
    NvU32               dwFlags;
    NvU32               eGMode;
    NvU32               dwStartX;
    NvU32               dwStartY;
    NvU32               dwTargetWidth;
    NvU32               dwTargetHeight;
    NvU32               dwWaitTime;
    NvFBCFrameGrabInfo *pNvFBCFrameGrabInfo;
    NvU32               dwReserved[56];
    void               *pReserved[31];
};

class INvFBCToSys_v4 {
public:
    virtual NVFBCRESULT NvFBCToSysSetUp(NVFBC_TOSYS_SETUP_PARAMS *pParam) = 0;
    virtual NVFBCRESULT NvFBCToSysGrabFrame(NVFBC_TOSYS_GRAB_FRAME_PARAMS *pParam) = 0;
    virtual NVFBCRESULT NvFBCToSysGPUBasedCPUSleep(NvS64 qwMicroSeconds) = 0;
    virtual NVFBCRESULT NvFBCToSysRelease() = 0;
};

using NvFBCToSysInterface = INvFBCToSys_v4;

constexpr NvU32 kStatusExVer  = nvfbc_struct_version<NvFBCStatusEx>(2u);
constexpr NvU32 kCreateVer    = nvfbc_struct_version<NvFBCCreateParams>(2u);
constexpr NvU32 kToSysSetupV3 = nvfbc_struct_version<NVFBC_TOSYS_SETUP_PARAMS>(3u);
constexpr NvU32 kToSysGrabV1  = nvfbc_struct_version<NVFBC_TOSYS_GRAB_FRAME_PARAMS>(1u);
#else
using NvFBCToSysInterface = NvFBCToSys;
constexpr DWORD kStatusExVer  = NVFBC_STATUS_VER;
constexpr DWORD kCreateVer    = NVFBC_CREATE_PARAMS_VER;
constexpr DWORD kToSysSetupV3 = NVFBC_TOSYS_SETUP_PARAMS_VER;
constexpr DWORD kToSysGrabV1  = NVFBC_TOSYS_GRAB_FRAME_PARAMS_VER;
constexpr DWORD BMV_NVFBC_TO_SYS     = NVFBC_TO_SYS;
constexpr DWORD BMV_NVFBC_TO_SYS_VER = NVFBC_TO_SYS_VER;
#endif

} /* namespace nvfbc_abi */

namespace {

using namespace nvfbc_abi;

using PfnNvFBCGetStatusEx = NVFBCRESULT(WINAPI *)(NvFBCStatusEx *);
using PfnNvFBCCreateEx    = NVFBCRESULT(WINAPI *)(NvFBCCreateParams *);

const char *nvfbc_result_name(NVFBCRESULT rc) noexcept {
    switch (rc) {
        case NVFBC_SUCCESS:
            return "NVFBC_SUCCESS";
        case NVFBC_ERROR_INVALID_CALL:
            return "NVFBC_ERROR_INVALID_CALL";
        case NVFBC_ERROR_INVALID_PARAM:
            return "NVFBC_ERROR_INVALID_PARAM";
        case NVFBC_ERROR_INSUFFICIENT_PRIVILEGES:
            return "NVFBC_ERROR_INSUFFICIENT_PRIVILEGES";
        case NVFBC_ERROR_MAX_CLIENTS_REACHED:
            return "NVFBC_ERROR_MAX_CLIENTS_REACHED";
        case NVFBC_ERROR_DRIVER_FAILURE:
            return "NVFBC_ERROR_DRIVER_FAILURE";
        case NVFBC_ERROR_UNSUPPORTED_PLATFORM:
            return "NVFBC_ERROR_UNSUPPORTED_PLATFORM";
        case NVFBC_ERROR_PROTECTED_CONTENT:
            return "NVFBC_ERROR_PROTECTED_CONTENT";
        case NVFBC_ERROR_INVALIDATED_SESSION:
            return "NVFBC_ERROR_INVALIDATED_SESSION";
        case NVFBC_ERROR_DYNAMIC_DISABLE:
            return "NVFBC_ERROR_DYNAMIC_DISABLE";
#ifndef BMV_HAVE_NVFBC_SDK
        case NVFBC_ERROR_INVALID_LICENSE:
            return "NVFBC_ERROR_INVALID_LICENSE";
        case NVFBC_ERROR_TIMEOUT:
            return "NVFBC_ERROR_TIMEOUT";
#endif
        default:
            return "NVFBC_ERROR";
    }
}

void log_nvfbc_entitlement_hint() {
    std::fprintf(stderr,
                 "[bmv-guest] Note: NVIDIA restricts NvFBC64.dll on Windows 10/11 to "
                 "Quadro / RTX Workstation / GRID / vGPU GPUs.\n"
                 "[bmv-guest] Do NOT patch signed NVIDIA DLLs (breaks HVCI / Secure Boot / DSE). "
                 "Falling back to DXGI Desktop Duplication.\n");
}

} /* namespace */

struct NvfbcBackend::Impl {
    HMODULE              dll             = nullptr;
    NvFBCToSysInterface *to_sys          = nullptr;
    void                *frame_buf       = nullptr;
    uint32_t             expected_width  = 0;
    uint32_t             expected_height = 0;
};

NvfbcBackend::NvfbcBackend() : impl_(new Impl()) {}

NvfbcBackend::~NvfbcBackend() {
    shutdown();
    delete impl_;
    impl_ = nullptr;
}

bool NvfbcBackend::is_initialized() const noexcept {
    return impl_ != nullptr && impl_->to_sys != nullptr && impl_->frame_buf != nullptr;
}

void NvfbcBackend::shutdown() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    if (impl_->to_sys != nullptr) {
        impl_->to_sys->NvFBCToSysRelease();
        impl_->to_sys = nullptr;
    }
    impl_->frame_buf       = nullptr;
    impl_->expected_width  = 0;
    impl_->expected_height = 0;
    if (impl_->dll != nullptr) {
        FreeLibrary(impl_->dll);
        impl_->dll = nullptr;
    }
}

bool NvfbcBackend::initialize(uint32_t adapter_index,
                              uint32_t expected_width,
                              uint32_t expected_height,
                              bool enable_cursor) {
    shutdown();

    impl_->dll = LoadLibraryW(L"NvFBC64.dll");
    if (impl_->dll == nullptr) {
        std::fprintf(stderr,
                     "[bmv-guest] NvFBC unavailable: NvFBC64.dll not found (err=%lu). "
                     "Falling back to DXGI.\n",
                     static_cast<unsigned long>(GetLastError()));
        return false;
    }

    auto *fn_status = reinterpret_cast<PfnNvFBCGetStatusEx>(
        reinterpret_cast<uintptr_t>(GetProcAddress(impl_->dll, "NvFBC_GetStatusEx")));
    auto *fn_create = reinterpret_cast<PfnNvFBCCreateEx>(
        reinterpret_cast<uintptr_t>(GetProcAddress(impl_->dll, "NvFBC_CreateEx")));
    if (fn_create == nullptr) {
        std::fprintf(stderr,
                     "[bmv-guest] NvFBC64.dll missing NvFBC_CreateEx export. Falling back to DXGI.\n");
        shutdown();
        return false;
    }

    if (fn_status != nullptr) {
        NvFBCStatusEx status{};
        status.dwVersion    = kStatusExVer;
        status.dwAdapterIdx = adapter_index;
        const NVFBCRESULT s_rc = fn_status(&status);
        if (s_rc == NVFBC_SUCCESS) {
            if (!status.bIsCapturePossible || !status.bCanCreateNow) {
                std::fprintf(stderr,
                             "[bmv-guest] NvFBC_GetStatusEx reports capture unavailable "
                             "(possible=%u, canCreate=%u, currentlyCapturing=%u, ver=0x%x).\n",
                             static_cast<unsigned>(status.bIsCapturePossible),
                             static_cast<unsigned>(status.bCanCreateNow),
                             static_cast<unsigned>(status.bCurrentlyCapturing),
                             static_cast<unsigned>(status.dwNvFBCVersion));
                log_nvfbc_entitlement_hint();
                shutdown();
                return false;
            }
        }
    }

    NvFBCCreateParams create_params{};
    create_params.dwVersion          = kCreateVer;
    create_params.dwInterfaceType    = BMV_NVFBC_TO_SYS;
    create_params.dwInterfaceVersion = BMV_NVFBC_TO_SYS_VER;
    create_params.dwAdapterIdx       = adapter_index;

    const NVFBCRESULT c_rc = fn_create(&create_params);
    if (c_rc != NVFBC_SUCCESS || create_params.pNvFBC == nullptr) {
        std::fprintf(stderr, "[bmv-guest] NvFBC_CreateEx(TO_SYS) failed: %s (%d)\n",
                     nvfbc_result_name(c_rc), static_cast<int>(c_rc));
        if (c_rc == NVFBC_ERROR_UNSUPPORTED_PLATFORM ||
            c_rc == NVFBC_ERROR_INSUFFICIENT_PRIVILEGES ||
            c_rc == NVFBC_ERROR_DYNAMIC_DISABLE
#ifndef BMV_HAVE_NVFBC_SDK
            || c_rc == NVFBC_ERROR_INVALID_LICENSE
#endif
        ) {
            log_nvfbc_entitlement_hint();
        }
        shutdown();
        return false;
    }

    impl_->to_sys = static_cast<NvFBCToSysInterface *>(create_params.pNvFBC);

    NVFBC_TOSYS_SETUP_PARAMS setup{};
    setup.dwVersion     = kToSysSetupV3;
    setup.eMode         = NVFBC_TOSYS_ARGB;
    setup.bWithHWCursor = enable_cursor ? 1u : 0u;
    setup.bDiffMap      = 0u;
    setup.ppBuffer      = &impl_->frame_buf;

    const NVFBCRESULT su_rc = impl_->to_sys->NvFBCToSysSetUp(&setup);
    if (su_rc != NVFBC_SUCCESS || impl_->frame_buf == nullptr) {
        std::fprintf(stderr, "[bmv-guest] NvFBCToSysSetUp(ARGB) failed: %s (%d)\n",
                     nvfbc_result_name(su_rc), static_cast<int>(su_rc));
        shutdown();
        return false;
    }

    impl_->expected_width  = expected_width;
    impl_->expected_height = expected_height;
    return true;
}

NvfbcAcquireResult NvfbcBackend::acquire_to_texture(ID3D11DeviceContext *context,
                                                    ID3D11Texture2D *dst_tex,
                                                    uint32_t copy_width,
                                                    uint32_t copy_height,
                                                    uint32_t timeout_ms,
                                                    uint64_t &out_timestamp_qpc) {
    if (!is_initialized() || context == nullptr || dst_tex == nullptr) {
        return NvfbcAcquireResult::AccessLost;
    }

    NvFBCFrameGrabInfo grab_info{};
    NVFBC_TOSYS_GRAB_FRAME_PARAMS grab{};
    grab.dwVersion           = kToSysGrabV1;
    grab.dwFlags             = (timeout_ms > 0u) ? NVFBC_TOSYS_WAIT_WITH_TIMEOUT : NVFBC_TOSYS_NOWAIT;
    grab.eGMode              = NVFBC_TOSYS_SOURCEMODE_FULL;
    grab.dwStartX            = 0u;
    grab.dwStartY            = 0u;
    grab.dwTargetWidth       = 0u;
    grab.dwTargetHeight      = 0u;
    grab.dwWaitTime          = timeout_ms;
    grab.pNvFBCFrameGrabInfo = &grab_info;

    const NVFBCRESULT rc = impl_->to_sys->NvFBCToSysGrabFrame(&grab);
    if (rc == NVFBC_ERROR_INVALIDATED_SESSION) {
        return NvfbcAcquireResult::AccessLost;
    }
#ifndef BMV_HAVE_NVFBC_SDK
    if (rc == NVFBC_ERROR_TIMEOUT) {
        return NvfbcAcquireResult::Timeout;
    }
#endif
    if (rc != NVFBC_SUCCESS) {
        return NvfbcAcquireResult::AccessLost;
    }

    if (grab_info.bMustRecreate != 0u ||
        grab_info.dwWidth != impl_->expected_width ||
        grab_info.dwHeight != impl_->expected_height ||
        grab_info.dwBufferWidth < copy_width) {
        return NvfbcAcquireResult::AccessLost;
    }

    /* Upload NvFBC ARGB/BGRA system-memory buffer straight into our D3D11 VRAM texture */
    D3D11_BOX dst_box{};
    dst_box.left   = 0;
    dst_box.top    = 0;
    dst_box.front  = 0;
    dst_box.right  = copy_width;
    dst_box.bottom = copy_height;
    dst_box.back   = 1;

    const UINT row_pitch = grab_info.dwBufferWidth * 4u;
    context->UpdateSubresource(dst_tex, 0, &dst_box, impl_->frame_buf, row_pitch, 0);

    LARGE_INTEGER now_qpc{};
    QueryPerformanceCounter(&now_qpc);
    out_timestamp_qpc = static_cast<uint64_t>(now_qpc.QuadPart);
    return NvfbcAcquireResult::Ok;
}

} /* namespace bmv::guest */
