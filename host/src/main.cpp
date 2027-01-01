#include "frame_reader.hpp"
#include "ram_scanner.hpp"
#include "renderer.hpp"
#include "video_decoder.hpp"

#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

int64_t monotonic_ns() noexcept {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * INT64_C(1000000000) + ts.tv_nsec;
}

void print_usage() {
    std::puts("Usage: bmv-host (--vm <name> | --pid <qemu-pid> | --file <path>) [options]");
    std::puts("  --vm <name>          Attach to libvirt domain's shared QEMU RAM backing");
    std::puts("  --pid <qemu-pid>     Attach to QEMU process's shared memfd/hugetlbfs FD");
    std::puts("  --file <path>        Map explicit QEMU memory-backend-file path (PROT_READ)");
    std::puts("  --fullscreen         Start in fullscreen (F11 / Alt+Enter toggles)");
    std::puts("  --borderless         Desktop-sized borderless window (Shift+F11; avoids X11 flip queue lag)");
    std::puts("  --vsync              Enable GL swap interval 1 (default: 0)");
    std::puts("  --sw-decode          Force CPU software decode for H.264/HEVC (default: VA-API/NVDEC)");
    std::puts("  --no-dmabuf          Disable VA-API -> EGLImage zero-copy DMA-BUF interop (use PBO upload)");
    std::puts("  --pin-core <cpu>     Pin host viewer thread to a housekeeping CPU core");
    std::puts("  --help               Show this help");
}

void pin_to_core(int core) {
    if (core < 0) {
        return;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<size_t>(core), &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0) {
        std::fprintf(stderr, "[bmv-host] Warning: failed to pin thread to CPU %d\n", core);
    } else {
        std::printf("[bmv-host] Pinned viewer thread to host CPU %d\n", core);
    }
}

} /* namespace */

int main(int argc, char **argv) {
    std::string vm_name;
    std::string file_path;
    pid_t       qemu_pid   = 0;
    int         pin_core   = -1;
    bool        sw_decode  = false;
    bmv::host::RendererConfig rcfg{};

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else if (std::strcmp(argv[i], "--vm") == 0 && i + 1 < argc) {
            vm_name = argv[++i];
        } else if (std::strcmp(argv[i], "--file") == 0 && i + 1 < argc) {
            file_path = argv[++i];
        } else if (std::strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
            qemu_pid = static_cast<pid_t>(std::strtol(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--fullscreen") == 0) {
            rcfg.fullscreen = true;
        } else if (std::strcmp(argv[i], "--borderless") == 0) {
            rcfg.borderless = true;
        } else if (std::strcmp(argv[i], "--vsync") == 0) {
            rcfg.vsync = true;
        } else if (std::strcmp(argv[i], "--sw-decode") == 0) {
            sw_decode = true;
        } else if (std::strcmp(argv[i], "--no-dmabuf") == 0) {
            rcfg.enable_dmabuf = false;
        } else if (std::strcmp(argv[i], "--pin-core") == 0 && i + 1 < argc) {
            pin_core = static_cast<int>(std::strtol(argv[++i], nullptr, 10));
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage();
            return 1;
        }
    }

    if (vm_name.empty() && file_path.empty() && qemu_pid <= 0) {
        print_usage();
        return 1;
    }

    pin_to_core(pin_core);

    bmv::host::RamScanner scanner;
    bool opened = false;
    if (!file_path.empty()) {
        opened = scanner.open_file(file_path);
    } else if (qemu_pid > 0) {
        opened = scanner.open_qemu_pid(qemu_pid);
    } else {
        opened = scanner.open_libvirt_vm(vm_name);
    }
    if (!opened) {
        return 1;
    }

    bmv::host::Renderer renderer;
    if (!renderer.initialize(rcfg)) {
        return 1;
    }

    bmv::host::FrameReader  reader;
    bmv::host::VideoDecoder decoder;
    bmv::host::FrameOutput  frame_out{};
    bmv::host::FrameOutput  decoded_out{};
    bmv::host::CursorOutput cursor_out{};

    bool    waiting_logged = false;
    bool    needs_redraw   = false;
    bool    pending_cursor = false;
    int64_t last_swap_ns   = 0;
    int64_t last_scan_ns   = 0;

    while (renderer.pump_events(needs_redraw)) {
        if (!scanner.has_session()) {
            const int64_t now = monotonic_ns();
            if (last_scan_ns == 0 || (now - last_scan_ns) >= INT64_C(350000000)) {
                last_scan_ns = now;
                if (scanner.scan_session()) {
                    waiting_logged = false;
                    pending_cursor = false;
                    reader.reset();
                    decoder.reset_sync();
                    renderer.set_title("BarelyMetalView — " +
                                       std::to_string(scanner.width()) + "x" +
                                       std::to_string(scanner.height()));
                    continue;
                }
            }

            if (!waiting_logged) {
                std::puts("[bmv-host] Waiting for bmv-guest session in guest RAM...");
                renderer.set_title("BarelyMetalView — Waiting for guest...");
                renderer.clear_display();
                waiting_logged = true;
            }

            /* Animate idle starfield smoothly at ~60 FPS while scanning RAM every 350 ms */
            renderer.render();
            usleep(16000);
            continue;
        }

        bool present_now = needs_redraw;
        bool has_decoded_ready = false;
        bool decoded_limited   = true;

        /*
         * For encoded streams, drain all currently queued in-order slots (up to 4)
         * before presenting the freshest decoded frame so P-frames are never skipped!
         */
        const int max_drain = bmv_format_is_encoded(static_cast<uint32_t>(scanner.format())) ? 4 : 1;
        for (int iter = 0; iter < max_drain; ++iter) {
            const auto status = reader.poll(scanner, frame_out, cursor_out);
            if (status == bmv::host::PollStatus::SessionLost) {
                const uint64_t prev_sid = scanner.session_id();
                if (scanner.scan_session()) {
                    reader.reset();
                    decoder.reset_sync();
                    if (scanner.session_id() != prev_sid) {
                        renderer.set_title("BarelyMetalView — " +
                                           std::to_string(scanner.width()) + "x" +
                                           std::to_string(scanner.height()));
                    }
                } else {
                    std::puts("[bmv-host] Guest session ended or resized; waiting...");
                    scanner.clear_session();
                    decoder.reset_sync();
                    renderer.clear_display();
                    renderer.render();
                    waiting_logged = true;
                }
                has_decoded_ready = false;
                present_now       = false;
                break;
            }

            if (status != bmv::host::PollStatus::Updated) {
                break;
            }

            if (cursor_out.updated) {
                renderer.update_cursor(cursor_out);
                pending_cursor = true;
            }

            if (frame_out.updated) {
                const auto fmt = static_cast<bmv_format_t>(frame_out.desc.format);
                if (bmv_format_is_encoded(frame_out.desc.format)) {
                    if (decoder.active_codec() != fmt) {
                        decoder.initialize(fmt, sw_decode);
                    }
                    if (decoder.decode_packet(frame_out)) {
                        has_decoded_ready = true;
                    }
                } else {
                    renderer.upload_frame(frame_out, false);
                    present_now    = true;
                    pending_cursor = false;
                    break;
                }
            } else {
                break;
            }
        }

        if (has_decoded_ready) {
            bool uploaded_zero_copy = false;
            if (renderer.supports_dmabuf() && decoder.has_vaapi_frame()) {
                bmv::host::DmabufFrame dmabuf;
                if (decoder.export_vaapi_dmabuf(dmabuf) &&
                    renderer.upload_dmabuf_frame(std::move(dmabuf))) {
                    uploaded_zero_copy = true;
                }
            }
            if (!uploaded_zero_copy && decoder.download_to_cpu(decoded_out, decoded_limited)) {
                renderer.upload_frame(decoded_out, decoded_limited);
                uploaded_zero_copy = true;
            }
            if (uploaded_zero_copy) {
                present_now    = true;
                pending_cursor = false;
            }
        }

        /*
         * Coalesce rapid 1000 Hz cursor-only swaps so fullscreen X11/DRI3 never
         * floods its swapchain FIFO faster than the host display can scan out.
         */
        if (pending_cursor && !present_now) {
            const double hz = renderer.host_refresh_hz();
            const double cap_hz = renderer.is_fullscreen() ? hz : (hz * 2.0);
            const int64_t min_interval_ns =
                static_cast<int64_t>(1000000000.0 / (cap_hz > 30.0 ? cap_hz : 60.0));
            if ((monotonic_ns() - last_swap_ns) >= min_interval_ns) {
                present_now    = true;
                pending_cursor = false;
            }
        }

        if (present_now) {
            renderer.render();
            last_swap_ns = monotonic_ns();
        } else {
            reader.sleep_until_next_poll(scanner, false);
        }
    }

    std::printf("[bmv-host] Exiting (frames=%llu, torn_retries=%llu, keyframe_drops=%llu)\n",
                static_cast<unsigned long long>(reader.frames_received()),
                static_cast<unsigned long long>(reader.torn_retries()),
                static_cast<unsigned long long>(decoder.keyframe_drops()));
    return 0;
}
