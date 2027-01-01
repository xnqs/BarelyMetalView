#include "dxgi_capture.hpp"
#include "mem_ring.hpp"
#include "service.hpp"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

std::atomic<bool> g_running{true};

BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_running.store(false, std::memory_order_release);
            return TRUE;
        default:
            return FALSE;
    }
}

std::wstring utf8_to_wide(const char *s) {
    if (s == nullptr || *s == '\0') {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (needed <= 1) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), needed);
    return out;
}

void print_usage() {
    std::puts("Usage: bmv-guest [options]");
    std::puts("  --capture dxgi|wgc|nvfbc      Capture backend (default: dxgi; wgc/nvfbc auto-fallback to dxgi)");
    std::puts("  --format nv12|bgra|h264|hevc  Pixel/codec format (default: nv12)");
    std::puts("  --encoder auto|nvenc|amf|mf   HW encoder backend for h264/hevc (default: auto = native NVENC/AMF)");
    std::puts("  --preset p1..p7               Native NVENC/AMF quality preset (default: p3; p1=fastest, p7=highest)");
    std::puts("  --no-intra-refresh            Disable Cyclic Intra-Refresh (CIR) on native NVENC/AMF");
    std::puts("  --bitrate <mbps>              HW encode bitrate in Mbps for h264/hevc (default: 25)");
    std::puts("  --gop <frames>                HW encode IDR/CIR interval in frames (default: 30)");
    std::puts("  --max-fps <hz>                Cap capture FPS (default: 0 = display refresh rate)");
    std::puts("  --pages auto|2m|4k            Backing page size (default: auto = 2m with 4k fallback)");
    std::puts("  --adapter <idx>               DXGI adapter index (default: 0)");
    std::puts("  --output <idx>                DXGI output index (default: 0)");
    std::puts("  --slots <2..4>                Ring buffer slots (default: 4)");
    std::puts("  --no-cursor                   Disable separate hardware cursor plane");
    std::puts("  --install-service             Install & start LocalSystem auto-start service");
    std::puts("  --uninstall-service           Stop & remove the Windows service");
    std::puts("  --service-name <name>         Custom Windows service name (default: BMVDisplaySvc)");
    std::puts("  --help                        Show this help");
}

bool should_stop(HANDLE stop_evt) noexcept {
    if (!g_running.load(std::memory_order_acquire)) {
        return true;
    }
    if (stop_evt != nullptr && WaitForSingleObject(stop_evt, 0) == WAIT_OBJECT_0) {
        return true;
    }
    return false;
}

} /* namespace */

int main(int argc, char **argv) {
    bmv::guest::CaptureConfig cfg{};
    std::wstring service_name = bmv::guest::kDefaultServiceName;
    std::wstring stop_event_name;
    std::vector<std::wstring> forwarded_args;

    enum class RunMode {
        Interactive,
        InstallService,
        UninstallService,
        ServiceDispatcher,
        ConsoleWorker
    };
    RunMode mode = RunMode::Interactive;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else if (std::strcmp(argv[i], "--install-service") == 0) {
            mode = RunMode::InstallService;
        } else if (std::strcmp(argv[i], "--uninstall-service") == 0) {
            mode = RunMode::UninstallService;
        } else if (std::strcmp(argv[i], "--service") == 0) {
            mode = RunMode::ServiceDispatcher;
        } else if (std::strcmp(argv[i], "--worker") == 0) {
            mode = RunMode::ConsoleWorker;
        } else if (std::strcmp(argv[i], "--service-name") == 0 && i + 1 < argc) {
            service_name = utf8_to_wide(argv[++i]);
        } else if (std::strcmp(argv[i], "--stop-event") == 0 && i + 1 < argc) {
            stop_event_name = utf8_to_wide(argv[++i]);
        } else if (std::strcmp(argv[i], "--capture") == 0 && i + 1 < argc) {
            const char *val = argv[++i];
            forwarded_args.push_back(L"--capture");
            forwarded_args.push_back(utf8_to_wide(val));
            if (std::strcmp(val, "dxgi") == 0) {
                cfg.capture = bmv::guest::CaptureBackend::Dxgi;
            } else if (std::strcmp(val, "wgc") == 0) {
                cfg.capture = bmv::guest::CaptureBackend::Wgc;
            } else if (std::strcmp(val, "nvfbc") == 0) {
                cfg.capture = bmv::guest::CaptureBackend::Nvfbc;
            } else {
                std::fprintf(stderr, "Unknown capture backend: %s (expected dxgi|wgc|nvfbc)\n", val);
                return 1;
            }
        } else if (std::strcmp(argv[i], "--format") == 0 && i + 1 < argc) {
            const char *val = argv[++i];
            forwarded_args.push_back(L"--format");
            forwarded_args.push_back(utf8_to_wide(val));
            if (std::strcmp(val, "nv12") == 0) {
                cfg.format = BMV_FMT_RAW_NV12;
            } else if (std::strcmp(val, "bgra") == 0) {
                cfg.format = BMV_FMT_RAW_BGRA;
            } else if (std::strcmp(val, "h264") == 0) {
                cfg.format = BMV_FMT_H264_ANNEXB;
            } else if (std::strcmp(val, "hevc") == 0 || std::strcmp(val, "h265") == 0) {
                cfg.format = BMV_FMT_HEVC_ANNEXB;
            } else {
                std::fprintf(stderr, "Unknown format: %s (expected nv12|bgra|h264|hevc)\n", val);
                return 1;
            }
        } else if (std::strcmp(argv[i], "--encoder") == 0 && i + 1 < argc) {
            const char *val = argv[++i];
            forwarded_args.push_back(L"--encoder");
            forwarded_args.push_back(utf8_to_wide(val));
            if (std::strcmp(val, "auto") == 0) {
                cfg.encoder = bmv::guest::EncoderBackend::Auto;
            } else if (std::strcmp(val, "nvenc") == 0) {
                cfg.encoder = bmv::guest::EncoderBackend::Nvenc;
            } else if (std::strcmp(val, "amf") == 0) {
                cfg.encoder = bmv::guest::EncoderBackend::Amf;
            } else if (std::strcmp(val, "mf") == 0) {
                cfg.encoder = bmv::guest::EncoderBackend::MediaFoundation;
            } else {
                std::fprintf(stderr, "Unknown encoder: %s (expected auto|nvenc|amf|mf)\n", val);
                return 1;
            }
        } else if (std::strcmp(argv[i], "--preset") == 0 && i + 1 < argc) {
            const char *val = argv[++i];
            forwarded_args.push_back(L"--preset");
            forwarded_args.push_back(utf8_to_wide(val));
            const char *digits = (val[0] == 'p' || val[0] == 'P') ? (val + 1) : val;
            const unsigned long parsed = std::strtoul(digits, nullptr, 10);
            if (parsed < 1ul || parsed > 7ul) {
                std::fprintf(stderr, "Invalid preset: %s (expected p1..p7 or 1..7)\n", val);
                return 1;
            }
            cfg.preset_level = static_cast<uint32_t>(parsed);
        } else if (std::strcmp(argv[i], "--no-intra-refresh") == 0) {
            forwarded_args.push_back(L"--no-intra-refresh");
            cfg.intra_refresh = false;
        } else if (std::strcmp(argv[i], "--bitrate") == 0 && i + 1 < argc) {
            const char *val = argv[++i];
            forwarded_args.push_back(L"--bitrate");
            forwarded_args.push_back(utf8_to_wide(val));
            cfg.bitrate_mbps = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
        } else if (std::strcmp(argv[i], "--gop") == 0 && i + 1 < argc) {
            const char *val = argv[++i];
            forwarded_args.push_back(L"--gop");
            forwarded_args.push_back(utf8_to_wide(val));
            cfg.gop_frames = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
        } else if (std::strcmp(argv[i], "--max-fps") == 0 && i + 1 < argc) {
            const char *val = argv[++i];
            forwarded_args.push_back(L"--max-fps");
            forwarded_args.push_back(utf8_to_wide(val));
            cfg.max_fps = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
        } else if (std::strcmp(argv[i], "--pages") == 0 && i + 1 < argc) {
            const char *val = argv[++i];
            forwarded_args.push_back(L"--pages");
            forwarded_args.push_back(utf8_to_wide(val));
            if (std::strcmp(val, "auto") == 0) {
                cfg.page_mode = bmv::guest::PageMode::Auto;
            } else if (std::strcmp(val, "2m") == 0) {
                cfg.page_mode = bmv::guest::PageMode::Large2M;
            } else if (std::strcmp(val, "4k") == 0) {
                cfg.page_mode = bmv::guest::PageMode::Standard4K;
            } else {
                std::fprintf(stderr, "Unknown page mode: %s (expected auto|2m|4k)\n", val);
                return 1;
            }
        } else if (std::strcmp(argv[i], "--adapter") == 0 && i + 1 < argc) {
            const char *val = argv[++i];
            forwarded_args.push_back(L"--adapter");
            forwarded_args.push_back(utf8_to_wide(val));
            cfg.adapter_index = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
        } else if (std::strcmp(argv[i], "--output") == 0 && i + 1 < argc) {
            const char *val = argv[++i];
            forwarded_args.push_back(L"--output");
            forwarded_args.push_back(utf8_to_wide(val));
            cfg.output_index = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
        } else if (std::strcmp(argv[i], "--slots") == 0 && i + 1 < argc) {
            const char *val = argv[++i];
            forwarded_args.push_back(L"--slots");
            forwarded_args.push_back(utf8_to_wide(val));
            cfg.slot_count = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
            if (cfg.slot_count < BMV_MIN_SLOTS || cfg.slot_count > BMV_MAX_SLOTS) {
                std::fprintf(stderr, "--slots must be between %u and %u\n",
                             BMV_MIN_SLOTS, BMV_MAX_SLOTS);
                return 1;
            }
        } else if (std::strcmp(argv[i], "--no-cursor") == 0) {
            forwarded_args.push_back(L"--no-cursor");
            cfg.enable_cursor = false;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage();
            return 1;
        }
    }

    if (mode == RunMode::InstallService) {
        return bmv::guest::install_service(service_name, forwarded_args) ? 0 : 1;
    }
    if (mode == RunMode::UninstallService) {
        return bmv::guest::uninstall_service(service_name) ? 0 : 1;
    }
    if (mode == RunMode::ServiceDispatcher) {
        return bmv::guest::run_service_dispatcher(service_name, forwarded_args);
    }

    HANDLE stop_evt = nullptr;
    if (!stop_event_name.empty()) {
        stop_evt = OpenEventW(SYNCHRONIZE, FALSE, stop_event_name.c_str());
    }

    if (mode == RunMode::Interactive) {
        SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        /*
         * Disable Windows Console QuickEdit Mode so clicking the PowerShell/cmd window
         * while alt-tabbing can never pause stdout and deadlock bmv-guest inside std::printf.
         */
        HANDLE stdin_h = GetStdHandle(STD_INPUT_HANDLE);
        DWORD con_mode = 0;
        if (stdin_h != nullptr && stdin_h != INVALID_HANDLE_VALUE &&
            GetConsoleMode(stdin_h, &con_mode)) {
            constexpr DWORD kQuickEdit     = 0x0040u; /* ENABLE_QUICK_EDIT_MODE */
            constexpr DWORD kExtendedFlags = 0x0080u; /* ENABLE_EXTENDED_FLAGS */
            SetConsoleMode(stdin_h, (con_mode & ~kQuickEdit) | kExtendedFlags);
        }
    }

    bmv::guest::MemRing ring;
    bmv::guest::DxgiCapture capture;

    while (!should_stop(stop_evt)) {
        if (!capture.initialize(cfg, ring)) {
            if (stop_evt != nullptr) {
                WaitForSingleObject(stop_evt, 250);
            } else {
                Sleep(250);
            }
            continue;
        }

        while (!should_stop(stop_evt)) {
            const auto res = capture.capture_once(ring, 16u);
            if (res == bmv::guest::CaptureStepResult::AccessLost) {
                /*
                 * Keep `ring` alive across desktop transitions (UAC / Ctrl+Alt+Del / Lock / Logon)
                 * so 2 MiB MEM_LARGE_PAGES stay pinned with zero host re-scan if resolution matches.
                 */
                capture.shutdown();
                if (stop_evt != nullptr) {
                    WaitForSingleObject(stop_evt, 30);
                } else {
                    Sleep(30);
                }
                break;
            }
            if (res == bmv::guest::CaptureStepResult::FatalError) {
                g_running.store(false, std::memory_order_release);
                break;
            }
        }
    }

    capture.shutdown();
    ring.shutdown();
    if (stop_evt != nullptr) {
        CloseHandle(stop_evt);
    }
    if (mode == RunMode::Interactive) {
        std::puts("[bmv-guest] Clean shutdown complete.");
    }
    return 0;
}
