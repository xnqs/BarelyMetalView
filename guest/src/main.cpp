#include "dxgi_capture.hpp"
#include "mem_ring.hpp"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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

void print_usage() {
    std::puts("Usage: bmv-guest [options]");
    std::puts("  --format nv12|bgra   Pixel format (default: nv12)");
    std::puts("  --pages auto|2m|4k   Backing page size (default: auto = 2m with 4k fallback)");
    std::puts("  --adapter <idx>      DXGI adapter index (default: 0)");
    std::puts("  --output <idx>       DXGI output index (default: 0)");
    std::puts("  --slots <2..4>       Ring buffer slots (default: 4)");
    std::puts("  --no-cursor          Disable separate hardware cursor plane");
    std::puts("  --help               Show this help");
}

} /* namespace */

int main(int argc, char **argv) {
    bmv::guest::CaptureConfig cfg{};

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else if (std::strcmp(argv[i], "--format") == 0 && i + 1 < argc) {
            ++i;
            if (std::strcmp(argv[i], "nv12") == 0) {
                cfg.format = BMV_FMT_RAW_NV12;
            } else if (std::strcmp(argv[i], "bgra") == 0) {
                cfg.format = BMV_FMT_RAW_BGRA;
            } else {
                std::fprintf(stderr, "Unknown format: %s\n", argv[i]);
                return 1;
            }
        } else if (std::strcmp(argv[i], "--pages") == 0 && i + 1 < argc) {
            ++i;
            if (std::strcmp(argv[i], "auto") == 0) {
                cfg.page_mode = bmv::guest::PageMode::Auto;
            } else if (std::strcmp(argv[i], "2m") == 0) {
                cfg.page_mode = bmv::guest::PageMode::Large2M;
            } else if (std::strcmp(argv[i], "4k") == 0) {
                cfg.page_mode = bmv::guest::PageMode::Standard4K;
            } else {
                std::fprintf(stderr, "Unknown page mode: %s (expected auto|2m|4k)\n", argv[i]);
                return 1;
            }
        } else if (std::strcmp(argv[i], "--adapter") == 0 && i + 1 < argc) {
            cfg.adapter_index = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--output") == 0 && i + 1 < argc) {
            cfg.output_index = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--slots") == 0 && i + 1 < argc) {
            cfg.slot_count = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
            if (cfg.slot_count < BMV_MIN_SLOTS || cfg.slot_count > BMV_MAX_SLOTS) {
                std::fprintf(stderr, "--slots must be between %u and %u\n",
                             BMV_MIN_SLOTS, BMV_MAX_SLOTS);
                return 1;
            }
        } else if (std::strcmp(argv[i], "--no-cursor") == 0) {
            cfg.enable_cursor = false;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage();
            return 1;
        }
    }

    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    bmv::guest::MemRing ring;
    bmv::guest::DxgiCapture capture;

    while (g_running.load(std::memory_order_acquire)) {
        if (!capture.initialize(cfg, ring)) {
            Sleep(500);
            continue;
        }

        while (g_running.load(std::memory_order_acquire)) {
            const auto res = capture.capture_once(ring, 16u);
            if (res == bmv::guest::CaptureStepResult::AccessLost) {
                std::puts("[bmv-guest] DXGI access lost (mode switch / UAC); reinitializing...");
                capture.shutdown();
                ring.shutdown();
                Sleep(250);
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
    std::puts("[bmv-guest] Clean shutdown complete.");
    return 0;
}
