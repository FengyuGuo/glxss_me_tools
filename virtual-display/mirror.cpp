// glxss_mirror: software second screen for the GLXSS Me / G25.
//
// Captures the X11 desktop (whole screen, a fixed region, or a tracked window),
// scales it to the 640x400 panel and pushes frames over USB bulk EP 0x01.
// Dragging the tracked window keeps it on the glasses; that is as close to an
// extended monitor as userspace gets without a kernel virtual-output driver.

#include <libusb.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xcomposite.h>

#include <sys/ipc.h>
#include <sys/shm.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr uint16_t VID = 0x2e09;
constexpr uint16_t PID = 0x0030;
constexpr uint8_t EP_OUT = 0x01;
constexpr int LCD_INTERFACE = 3;

volatile std::sig_atomic_t g_stop = 0;
void on_sigint(int) { g_stop = 1; }

[[noreturn]] void die(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "error: ");
    std::vfprintf(stderr, fmt, ap);
    std::fprintf(stderr, "\n");
    va_end(ap);
    std::exit(1);
}

void log_info(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::printf("==> ");
    std::vprintf(fmt, ap);
    std::printf("\n");
    std::fflush(stdout);
    va_end(ap);
}

// ---- USB display ----

libusb_device_handle* open_glasses() {
    libusb_device_handle* handle = libusb_open_device_with_vid_pid(nullptr, VID, PID);
    if (!handle) return nullptr;
    libusb_set_auto_detach_kernel_driver(handle, 1);
    return handle;
}

void bulk_write(libusb_device_handle* handle, const uint8_t* data, size_t size,
                unsigned timeout_ms) {
    int transferred = 0;
    int rc = libusb_bulk_transfer(handle, EP_OUT, const_cast<uint8_t*>(data),
                                  static_cast<int>(size), &transferred, timeout_ms);
    if (rc < 0) die("bulk write: %s", libusb_strerror(static_cast<libusb_error>(rc)));
    if (static_cast<size_t>(transferred) != size) {
        die("short bulk write: %d of %zu", transferred, size);
    }
}

struct Panel {
    int width, height;
};

Panel panel_info(libusb_device_handle* handle) {
    uint8_t data[8] = {};
    int rc = libusb_control_transfer(handle, 0xA1, 4, 0, LCD_INTERFACE, data,
                                     sizeof(data), 1500);
    if (rc != 8) die("lcd info failed");
    return {static_cast<int>(data[0] | data[1] << 8),
            static_cast<int>(data[2] | data[3] << 8)};
}

// ---- X11 capture ----

struct Capture {
    Display* display = nullptr;
    Window root = 0;
    XImage* image = nullptr;
    XShmSegmentInfo shm{};
};

Capture open_capture() {
    Capture cap;
    cap.display = XOpenDisplay(nullptr);
    if (!cap.display) die("cannot open X display %s", XDisplayName(nullptr));
    cap.root = DefaultRootWindow(cap.display);
    return cap;
}

void alloc_image(Capture& cap, int width, int height) {
    if (cap.image) {
        XShmDetach(cap.display, &cap.shm);
        XDestroyImage(cap.image);
        shmdt(cap.shm.shmaddr);
        shmctl(cap.shm.shmid, IPC_RMID, nullptr);
        cap.image = nullptr;
    }
    Visual* visual = DefaultVisual(cap.display, DefaultScreen(cap.display));
    int depth = DefaultDepth(cap.display, DefaultScreen(cap.display));
    cap.image = XShmCreateImage(cap.display, visual, depth, ZPixmap, nullptr, &cap.shm,
                                width, height);
    if (!cap.image) die("XShmCreateImage failed");
    cap.shm.shmid = shmget(IPC_PRIVATE, cap.image->bytes_per_line * height,
                           IPC_CREAT | 0600);
    if (cap.shm.shmid < 0) die("shmget failed");
    cap.shm.shmaddr = cap.image->data = static_cast<char*>(shmat(cap.shm.shmid, nullptr, 0));
    if (cap.shm.shmaddr == reinterpret_cast<char*>(-1)) die("shmat failed");
    cap.shm.readOnly = False;
    XShmAttach(cap.display, &cap.shm);
    XSync(cap.display, False);
}

std::string window_title(Display* display, Window window) {
    Atom utf8 = XInternAtom(display, "UTF8_STRING", True);
    Atom net = XInternAtom(display, "_NET_WM_NAME", True);
    Atom type = 0;
    int format = 0;
    unsigned long count = 0, rest = 0;
    unsigned char* data = nullptr;
    if (net && utf8 &&
        XGetWindowProperty(display, window, net, 0, 1024, False, utf8, &type, &format,
                           &count, &rest, &data) == Success &&
        data) {
        std::string title(reinterpret_cast<char*>(data), count);
        XFree(data);
        return title;
    }
    char* name = nullptr;
    if (XFetchName(display, window, &name) && name) {
        std::string title(name);
        XFree(name);
        return title;
    }
    return {};
}

struct WindowInfo {
    Window id = 0;
    int x = 0, y = 0, width = 0, height = 0;
    std::string title;
};

std::vector<WindowInfo> list_windows(Display* display) {
    std::vector<WindowInfo> result;
    Window root = DefaultRootWindow(display);
    Window root_return, parent;
    Window* children = nullptr;
    unsigned int count = 0;
    if (!XQueryTree(display, root, &root_return, &parent, &children, &count)) return result;
    for (unsigned int i = 0; i < count; ++i) {
        XWindowAttributes attributes{};
        if (!XGetWindowAttributes(display, children[i], &attributes)) continue;
        if (attributes.map_state != IsViewable) continue;
        std::string title = window_title(display, children[i]);
        if (title.empty()) continue;
        int rx = 0, ry = 0;
        Window child = 0;
        XTranslateCoordinates(display, children[i], root, 0, 0, &rx, &ry, &child);
        result.push_back({children[i], rx, ry, attributes.width, attributes.height,
                          std::move(title)});
    }
    if (children) XFree(children);
    return result;
}

struct Rect {
    int x = 0, y = 0, width = 0, height = 0;
};

// Scale any XImage into the panel packet, letterboxed, BGRX -> RGBA.
void blit(const XImage* image, int panel_w, int panel_h, std::vector<uint8_t>& packet) {
    const int width = image->width, height = image->height;
    const int bpp = image->bits_per_pixel / 8;
    const uint8_t* pixels = reinterpret_cast<const uint8_t*>(image->data);

    double scale = std::min(static_cast<double>(panel_w) / width,
                            static_cast<double>(panel_h) / height);
    int fit_w = std::max(1, static_cast<int>(width * scale));
    int fit_h = std::max(1, static_cast<int>(height * scale));
    int off_x = (panel_w - fit_w) / 2;
    int off_y = (panel_h - fit_h) / 2;

    std::fill(packet.begin() + 16, packet.end(), 0);
    for (int y = 0; y < fit_h; ++y) {
        const uint8_t* src_row =
            pixels + static_cast<size_t>(y * height / fit_h) * image->bytes_per_line;
        uint8_t* dst_row = &packet[16 + static_cast<size_t>(off_y + y) * panel_w * 4];
        for (int x = 0; x < fit_w; ++x) {
            const uint8_t* src = src_row + static_cast<size_t>(x * width / fit_w) * bpp;
            uint8_t* dst = &dst_row[static_cast<size_t>(off_x + x) * 4];
            dst[0] = src[2];  // BGRX -> RGBA
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = 0xff;
        }
    }
}

// Capture a root-space rectangle (what is actually on screen).
void grab(Capture& cap, const Rect& rect, int panel_w, int panel_h,
          std::vector<uint8_t>& packet) {
    int width = cap.image ? cap.image->width : 0;
    int height = cap.image ? cap.image->height : 0;
    if (width != rect.width || height != rect.height) {
        alloc_image(cap, rect.width, rect.height);
        width = rect.width;
        height = rect.height;
    }
    if (!XShmGetImage(cap.display, cap.root, cap.image, rect.x, rect.y, AllPlanes)) {
        return;
    }
    blit(cap.image, panel_w, panel_h, packet);
}

// Read the window's own offscreen buffer instead of the screen area under it, so
// covered windows still show their content.
bool capture_window(Capture& cap, Window window, int panel_w, int panel_h,
                    std::vector<uint8_t>& packet) {
    XWindowAttributes attributes{};
    if (!XGetWindowAttributes(cap.display, window, &attributes)) return false;
    if (attributes.map_state != IsViewable) return false;  // minimized / hidden
    if (attributes.width <= 0 || attributes.height <= 0) return false;

    Pixmap pixmap = XCompositeNameWindowPixmap(cap.display, window);
    if (!pixmap) return false;
    XImage* image = XGetImage(cap.display, pixmap, 0, 0, attributes.width,
                              attributes.height, AllPlanes, ZPixmap);
    XFreePixmap(cap.display, pixmap);
    if (!image) return false;
    blit(image, panel_w, panel_h, packet);
    XDestroyImage(image);
    return true;
}

void parse_region(const char* text, Rect& rect) {
    if (std::sscanf(text, "%d,%d,%d,%d", &rect.x, &rect.y, &rect.width, &rect.height) != 4 ||
        rect.width <= 0 || rect.height <= 0) {
        die("region must be x,y,w,h");
    }
}

}  // namespace

int main(int argc, char** argv) {
    double fps = 20.0;
    double seconds = 0;  // 0 = until Ctrl+C
    std::string window_filter;
    Rect region;
    bool have_region = false;
    bool list_only = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--fps" && i + 1 < argc) fps = std::atof(argv[++i]);
        else if (arg == "--seconds" && i + 1 < argc) seconds = std::atof(argv[++i]);
        else if (arg == "--region" && i + 1 < argc) {
            parse_region(argv[++i], region);
            have_region = true;
        } else if (arg == "--window" && i + 1 < argc) window_filter = argv[++i];
        else if (arg == "--list-windows") list_only = true;
        else die("usage: %s [--fps N] [--seconds N] [--region x,y,w,h] [--window SUBSTR] "
                 "[--list-windows]", argv[0]);
    }
    if (fps <= 0 || fps > 60) die("fps must be in (0, 60]");

    Capture cap = open_capture();
    if (list_only) {
        for (const WindowInfo& info : list_windows(cap.display)) {
            std::printf("%dx%d+%d+%d  %s\n", info.width, info.height, info.x, info.y,
                        info.title.c_str());
        }
        XCloseDisplay(cap.display);
        return 0;
    }

    if (libusb_init(nullptr) < 0) die("libusb_init failed");
    libusb_device_handle* handle = open_glasses();
    if (!handle) die("G25 not found, boot the firmware first");
    if (libusb_claim_interface(handle, LCD_INTERFACE) < 0) {
        die("cannot claim interface 3 (is another client running?)");
    }
    Panel panel = panel_info(handle);
    const int screen_width = DisplayWidth(cap.display, DefaultScreen(cap.display));
    const int screen_height = DisplayHeight(cap.display, DefaultScreen(cap.display));
    log_info("panel %dx%d, X screen %dx%d", panel.width, panel.height, screen_width,
             screen_height);

    std::vector<uint8_t> packet(16 + static_cast<size_t>(panel.width) * panel.height * 4);
    auto put32 = [&](size_t off, uint32_t value) {
        packet[off + 0] = value & 0xff;
        packet[off + 1] = (value >> 8) & 0xff;
        packet[off + 2] = (value >> 16) & 0xff;
        packet[off + 3] = (value >> 24) & 0xff;
    };
    put32(0, static_cast<uint32_t>(panel.width));
    put32(4, static_cast<uint32_t>(panel.height));
    packet[8] = 1;

    std::signal(SIGINT, on_sigint);
    Rect target{0, 0, screen_width, screen_height};
    if (have_region) target = region;

    auto started = std::chrono::steady_clock::now();
    auto deadline = started;
    auto last_report = started;
    auto last_lookup = started - std::chrono::seconds(5);
    const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(1.0 / fps));
    int sent = 0;
    double send_sum = 0, worst_send = 0;
    Window tracked = 0;
    bool have_frame = false, reported_hidden = false, reported_missing = false;
    auto last_seen = started - std::chrono::seconds(60);
    auto last_hold_send = started - std::chrono::seconds(60);

    while (!g_stop) {
        auto now = std::chrono::steady_clock::now();
        if (seconds > 0 &&
            std::chrono::duration<double>(now - started).count() >= seconds) {
            break;
        }

        if (!window_filter.empty() &&
            std::chrono::duration<double>(now - last_lookup).count() >= 0.25) {
            last_lookup = now;
            Window previous = tracked;
            tracked = 0;
            for (const WindowInfo& info : list_windows(cap.display)) {
                if (info.title.find(window_filter) == std::string::npos) continue;
                tracked = info.id;
                target = {info.x, info.y, info.width, info.height};  // for logging
                last_seen = now;
                reported_missing = false;
                break;
            }
            if (tracked && tracked != previous) {
                log_info("tracking window 0x%lx", static_cast<unsigned long>(tracked));
            } else if (!tracked && previous && !reported_missing) {
                log_info("window vanished, holding the last frame for 10 s");
                reported_missing = true;
            }
        }

        bool send_frame = false;
        if (window_filter.empty()) {
            // XShmGetImage rejects rectangles that leave the root window.
            target.x = std::max(0, std::min(target.x, screen_width - 1));
            target.y = std::max(0, std::min(target.y, screen_height - 1));
            target.width = std::max(1, std::min(target.width, screen_width - target.x));
            target.height = std::max(1, std::min(target.height, screen_height - target.y));
            grab(cap, target, panel.width, panel.height, packet);
            send_frame = true;
        } else if (tracked) {
            // Composite capture ignores occlusion; a minimized window is unmapped,
            // so there is nothing new to grab and the panel keeps the last frame.
            send_frame = capture_window(cap, tracked, panel.width, panel.height, packet);
            if (send_frame) {
                have_frame = true;
                if (reported_hidden) {
                    log_info("window visible again");
                    reported_hidden = false;
                }
            } else if (have_frame && !reported_hidden) {
                log_info("window hidden (minimized?), holding the last frame");
                reported_hidden = true;
            }
        } else if (have_frame &&
                   std::chrono::duration<double>(now - last_seen).count() < 10.0) {
            send_frame = false;  // window closed or renamed, keep the last frame briefly
        } else {
            target = {0, 0, screen_width, screen_height};
            grab(cap, target, panel.width, panel.height, packet);
            send_frame = true;
        }

        // While frozen, refresh the identical frame occasionally so the panel never
        // decides the stream is idle.
        if (!send_frame && have_frame &&
            std::chrono::duration<double>(now - last_hold_send).count() >= 0.5) {
            send_frame = true;
            last_hold_send = now;
        }

        if (send_frame) {
            auto t0 = std::chrono::steady_clock::now();
            bulk_write(handle, packet.data(), packet.size(), 3000);
            double ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
            ++sent;
            send_sum += ms;
            worst_send = std::max(worst_send, ms);
        }

        now = std::chrono::steady_clock::now();
        double since = std::chrono::duration<double>(now - last_report).count();
        if (since >= 1.0) {
            log_info("sent %d frames, %.1f FPS, send avg %.1f ms worst %.1f ms, source %dx%d+%d+%d",
                     sent, sent / std::chrono::duration<double>(now - started).count(),
                     send_sum / std::max(1, sent), worst_send, target.width,
                     target.height, target.x, target.y);
            last_report = now;
        }

        deadline += period;
        std::this_thread::sleep_until(deadline);
    }

    libusb_release_interface(handle, LCD_INTERFACE);
    libusb_close(handle);
    libusb_exit(nullptr);
    XCloseDisplay(cap.display);
    log_info("stopped after %d frames", sent);
    return 0;
}
