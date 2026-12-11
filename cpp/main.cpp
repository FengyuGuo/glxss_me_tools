// Minimal C++ display client for the LLVision GLXSS Me / G25.
// Protocol mirrors glxss.py / lcd_stream.py; only libusb-1.0 is required.

#include <libusb.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr uint16_t VID = 0x2e09;
constexpr uint16_t PID = 0x0030;
constexpr uint16_t BOOT_VID = 0x03e7;
constexpr uint16_t BOOT_PID = 0x2150;
constexpr uint8_t EP_OUT = 0x01;
constexpr int LCD_INTERFACE = 3;
constexpr const char* DEFAULT_IMG = "G25_MainFW_1.9.2.decrypted.img";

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

libusb_device_handle* open_device(uint16_t vid, uint16_t pid, int* open_error = nullptr) {
    libusb_device** list = nullptr;
    ssize_t count = libusb_get_device_list(nullptr, &list);
    libusb_device_handle* handle = nullptr;
    for (ssize_t i = 0; i < count; ++i) {
        libusb_device_descriptor desc{};
        if (libusb_get_device_descriptor(list[i], &desc) < 0) continue;
        if (desc.idVendor != vid || desc.idProduct != pid) continue;
        int rc = libusb_open(list[i], &handle);
        if (rc < 0) {
            handle = nullptr;
            if (open_error) *open_error = rc;
        }
        break;
    }
    libusb_free_device_list(list, 1);
    if (handle) {
        libusb_set_auto_detach_kernel_driver(handle, 1);
    }
    return handle;
}

[[noreturn]] void die_no_access(uint16_t vid, uint16_t pid) {
    die("permission denied on %04x:%04x card: install tools/99-glxss.rules "
        "or run 'sudo chmod 0666 /dev/bus/usb/<bus>/<dev>'",
        vid, pid);
}

void check(int rc, const char* what) {
    if (rc < 0) {
        die("%s: %s (%d)", what, libusb_strerror(static_cast<libusb_error>(rc)), rc);
    }
}

// A1 <request> value index -> device, short reply means protocol error.
std::vector<uint8_t> control_read(libusb_device_handle* handle, uint8_t request,
                                  uint16_t value, uint16_t index, uint16_t length) {
    std::vector<uint8_t> reply(length);
    int rc = libusb_control_transfer(handle, 0xA1, request, value, index, reply.data(),
                                     length, 1500);
    if (rc != length) {
        die("control request %#x: got %d of %u bytes (%s)", request, rc, length,
            rc < 0 ? libusb_strerror(static_cast<libusb_error>(rc)) : "short reply");
    }
    return reply;
}

void bulk_write(libusb_device_handle* handle, const uint8_t* data, size_t size,
                unsigned timeout_ms) {
    int transferred = 0;
    int rc = libusb_bulk_transfer(handle, EP_OUT, const_cast<uint8_t*>(data),
                                  static_cast<int>(size), &transferred, timeout_ms);
    if (rc < 0) {
        die("bulk write: %s (%d)", libusb_strerror(static_cast<libusb_error>(rc)), rc);
    }
    if (static_cast<size_t>(transferred) != size) {
        die("short bulk write: %d of %zu bytes", transferred, size);
    }
}

struct LcdInfo {
    uint16_t width, height;
    uint8_t orientation, rotation;
    uint16_t brightness;
};

LcdInfo lcd_info(libusb_device_handle* handle) {
    auto data = control_read(handle, 4, 0, LCD_INTERFACE, 8);
    return {static_cast<uint16_t>(data[0] | data[1] << 8),
            static_cast<uint16_t>(data[2] | data[3] << 8),
            data[4],
            data[5],
            static_cast<uint16_t>(data[6] | data[7] << 8)};
}

// PPM P6 reader, enough for a protocol smoke test without extra dependencies.
bool read_ppm(const std::string& path, int& width, int& height,
              std::vector<uint8_t>& rgb) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::vector<char> buffer((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
    size_t pos = 0;
    auto token = [&]() -> std::string {
        while (pos < buffer.size()) {
            if (std::isspace(static_cast<unsigned char>(buffer[pos]))) {
                ++pos;
            } else if (buffer[pos] == '#') {
                while (pos < buffer.size() && buffer[pos] != '\n') ++pos;
            } else {
                break;
            }
        }
        std::string out;
        while (pos < buffer.size() &&
               !std::isspace(static_cast<unsigned char>(buffer[pos]))) {
            out.push_back(buffer[pos++]);
        }
        return out;
    };
    if (token() != "P6") return false;
    width = std::atoi(token().c_str());
    height = std::atoi(token().c_str());
    if (width <= 0 || height <= 0 || std::atoi(token().c_str()) != 255) return false;
    while (pos < buffer.size() &&
           std::isspace(static_cast<unsigned char>(buffer[pos]))) {
        ++pos;
    }
    size_t expect = static_cast<size_t>(width) * height * 3;
    if (buffer.size() - pos < expect) return false;
    rgb.assign(buffer.begin() + pos, buffer.begin() + pos + expect);
    return true;
}

std::vector<uint8_t> build_packet(const std::vector<uint8_t>& rgb, int sw, int sh,
                                  int dw, int dh) {
    // Letterbox into the panel, nearest-neighbour scaling (test-grade).
    double scale = std::min(static_cast<double>(dw) / sw, static_cast<double>(dh) / sh);
    int fw = static_cast<int>(sw * scale), fh = static_cast<int>(sh * scale);
    int ox = (dw - fw) / 2, oy = (dh - fh) / 2;

    std::vector<uint8_t> packet(16 + static_cast<size_t>(dw) * dh * 4, 0);
    auto put32 = [&](size_t off, uint32_t value) {
        packet[off + 0] = value & 0xff;
        packet[off + 1] = (value >> 8) & 0xff;
        packet[off + 2] = (value >> 16) & 0xff;
        packet[off + 3] = (value >> 24) & 0xff;
    };
    put32(0, dw);
    put32(4, dh);
    packet[8] = 1;  // same "unknown" byte the Python client sends

    for (int y = 0; y < dh; ++y) {
        bool inside_y = y >= oy && y < oy + fh;
        for (int x = 0; x < dw; ++x) {
            uint8_t* dst = &packet[16 + (static_cast<size_t>(y) * dw + x) * 4];
            dst[3] = 0xff;
            if (!inside_y || x < ox || x >= ox + fw) continue;
            int sx = (x - ox) * sw / fw;
            int sy = (y - oy) * sh / fh;
            const uint8_t* src = &rgb[(static_cast<size_t>(sy) * sw + sx) * 3];
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
        }
    }
    return packet;
}

// ---- camera: UVC extension unit 0x0400 on interface 0, YV12 on EP 0x81 ----

void camera_write(libusb_device_handle* handle, uint16_t selector, const uint8_t* data,
                  uint16_t length, uint16_t index = 0x0400) {
    int rc = libusb_control_transfer(handle, 0x21, 1, selector, index,
                                     const_cast<uint8_t*>(data), length, 3000);
    if (rc != length) {
        die("camera control %#x: %s", selector,
            rc < 0 ? libusb_strerror(static_cast<libusb_error>(rc)) : "short write");
    }
}

std::vector<uint8_t> camera_read_control(libusb_device_handle* handle,
                                         uint16_t selector, uint16_t length,
                                         uint16_t index = 0x0400) {
    std::vector<uint8_t> data(length);
    int rc = libusb_control_transfer(handle, 0xA1, 0x81, selector, index, data.data(),
                                     length, 3000);
    if (rc != length) die("camera read %#x failed", selector);
    return data;
}

struct CameraMode {
    const char* name;
    uint8_t index;
    int width, height;
};

const CameraMode CAMERA_MODES[] = {
    {"1920x1080", 1, 1920, 1080},
    {"1280x720", 3, 1280, 720},
    {"640x480", 4, 640, 480},
};

// One UVC payload: header in the first chunk, a short packet terminates it.
bool read_payload(libusb_device_handle* handle, std::vector<uint8_t>& payload) {
    payload.clear();
    std::vector<uint8_t> chunk(65536);
    for (;;) {
        int transferred = 0;
        int rc = libusb_bulk_transfer(handle, 0x81, chunk.data(),
                                      static_cast<int>(chunk.size()), &transferred, 700);
        if (rc == LIBUSB_ERROR_TIMEOUT) return false;
        if (rc < 0) die("camera read: %s", libusb_strerror(static_cast<libusb_error>(rc)));
        payload.insert(payload.end(), chunk.begin(), chunk.begin() + transferred);
        if (static_cast<size_t>(transferred) < chunk.size()) return true;
    }
}

int clamp255(int value) { return value < 0 ? 0 : value > 255 ? 255 : value; }

// BT.601 limited range, planes Y, V, U (the order this firmware sends).
void yv12_to_rgb(const uint8_t* yv12, int width, int height, std::vector<uint8_t>& rgb) {
    size_t plane = static_cast<size_t>(width) * height;
    const uint8_t* luma_plane = yv12;
    const uint8_t* v_plane = yv12 + plane;
    const uint8_t* u_plane = yv12 + plane + plane / 4;
    rgb.resize(plane * 3);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            int luma = clamp255((luma_plane[y * width + x] - 16) * 255 / 219);
            int u = u_plane[(y / 2) * (width / 2) + x / 2];
            int v = v_plane[(y / 2) * (width / 2) + x / 2];
            int cb = clamp255((u - 128) * 255 / 224 + 128) - 128;
            int cr = clamp255((v - 128) * 255 / 224 + 128) - 128;
            uint8_t* out = &rgb[(static_cast<size_t>(y) * width + x) * 3];
            out[0] = static_cast<uint8_t>(clamp255(luma + (1402 * cr + 500) / 1000));
            out[1] = static_cast<uint8_t>(
                clamp255(luma - (344 * cb + 714 * cr + 500) / 1000));
            out[2] = static_cast<uint8_t>(clamp255(luma + (1772 * cb + 500) / 1000));
        }
    }
}

void write_ppm(const std::string& path, const std::vector<uint8_t>& rgb, int width,
               int height) {
    std::ofstream out(path, std::ios::binary);
    if (!out) die("cannot write %s", path.c_str());
    out << "P6\n" << width << " " << height << "\n255\n";
    out.write(reinterpret_cast<const char*>(rgb.data()),
              static_cast<std::streamsize>(rgb.size()));
    if (!out) die("short write to %s", path.c_str());
}

void do_capture(libusb_device_handle* handle, const std::string& out_path,
                const std::string& mode_name) {
    const CameraMode* mode = nullptr;
    for (const CameraMode& candidate : CAMERA_MODES) {
        if (mode_name == candidate.name) mode = &candidate;
    }
    if (!mode) die("unknown mode %s (1920x1080|1280x720|640x480)", mode_name.c_str());

    check(libusb_claim_interface(handle, 0), "claim interface 0");
    check(libusb_claim_interface(handle, 1), "claim interface 1");
    check(libusb_clear_halt(handle, 0x81), "clear halt 0x81");

    uint8_t on = 1;
    uint8_t stream_off = 0;
    // Clear a stream left running by a previous crashed run; ignore failures.
    libusb_control_transfer(handle, 0x21, 1, 0x0D0D, 0x0400, &stream_off, 1, 1000);
    camera_write(handle, 0x0D0D, &on, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));  // ISP startup

    uint8_t probe[34] = {};
    probe[0] = 1;  // <H format 1
    probe[1] = 0;
    probe[2] = 1;  // <B stream 1
    probe[3] = mode->index;  // <B frame index
    uint32_t interval = 333333;  // 100 ns units, 30 fps
    std::memcpy(probe + 4, &interval, 4);
    uint32_t frame_size =
        static_cast<uint32_t>(mode->width) * static_cast<uint32_t>(mode->height) * 3 / 2;
    std::memcpy(probe + 18, &frame_size, 4);
    uint16_t max_payload = 16384;
    std::memcpy(probe + 22, &max_payload, 2);
    camera_write(handle, 0x0100, probe, sizeof(probe), 1);
    auto agreed = camera_read_control(handle, 0x0100, sizeof(probe), 1);
    char hex[128] = {};
    for (size_t i = 0; i < agreed.size() && i < 34; ++i)
        std::snprintf(hex + i * 2, 3, "%02x", agreed[i]);
    log_info("probe reply %s", hex);
    if (agreed[2] != 1 || agreed[3] != mode->index) die("unexpected UVC probe reply");
    camera_write(handle, 0x0200, agreed.data(), static_cast<uint16_t>(agreed.size()), 1);

    std::vector<uint8_t> payload, rgb;
    auto started = std::chrono::steady_clock::now();
    bool captured = false;
    for (int attempt = 0; attempt < 20 && !captured; ++attempt) {
        if (!read_payload(handle, payload)) continue;
        if (payload.size() < 2 || payload[0] < 2 || payload[0] > payload.size() ||
            (payload[1] & 0x40)) {
            continue;
        }
        size_t got = payload.size() - payload[0];
        if (got != frame_size) {
            log_info("dropping %zu-byte frame, want %u", got, frame_size);
            continue;
        }
        yv12_to_rgb(payload.data() + payload[0], mode->width, mode->height, rgb);
        captured = true;
    }
    double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - started)
                    .count();
    uint8_t off = 0;
    camera_write(handle, 0x0D0D, &off, 1);
    libusb_release_interface(handle, 1);
    libusb_release_interface(handle, 0);
    if (!captured) die("no valid %s frame received", mode_name.c_str());    write_ppm(out_path, rgb, mode->width, mode->height);
    log_info("%s %dx%d, %zu bytes YV12 in %.1f ms -> %s", mode_name.c_str(),
             mode->width, mode->height, payload.size() - payload[0], ms,
             out_path.c_str());
}

// ---- animated test pattern ----

volatile std::sig_atomic_t g_stop = 0;

void on_sigint(int) { g_stop = 1; }

void do_animate(libusb_device_handle* handle, double seconds, double fps_target) {
    LcdInfo info = lcd_info(handle);
    const int w = info.width, h = info.height;
    const int radius = h / 6;
    const int radius2 = radius * radius;
    const int bar_top = h - 12;

    std::vector<uint8_t> packet(16 + static_cast<size_t>(w) * h * 4, 0);
    auto put32 = [&](size_t off, uint32_t value) {
        packet[off + 0] = value & 0xff;
        packet[off + 1] = (value >> 8) & 0xff;
        packet[off + 2] = (value >> 16) & 0xff;
        packet[off + 3] = (value >> 24) & 0xff;
    };
    put32(0, static_cast<uint32_t>(w));
    put32(4, static_cast<uint32_t>(h));
    packet[8] = 1;

    uint8_t band[80];
    for (int i = 0; i < 80; ++i) band[i] = (i % 40) < 20 ? 1 : 0;

    auto started = std::chrono::steady_clock::now();
    auto deadline = started;
    auto last_report = started;
    const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(1.0 / fps_target));
    int sent = 0, frames_since = 0;
    double transfer_sum = 0, worst_ms = 0;
    log_info("animating %dx%d for %.1f s at %.0f FPS, Ctrl+C to stop", w, h, seconds,
             fps_target);

    while (!g_stop) {
        double t = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                 started)
                       .count();
        if (t >= seconds) break;

        int cx = w / 2 + static_cast<int>((w / 2 - radius - 8) * std::sin(t * 1.9));
        int cy = h / 2 + static_cast<int>((h / 2 - radius - 8) * std::sin(t * 2.7));
        int phase = static_cast<int>(t * 90.0) % 80;
        int filled = static_cast<int>(w * std::min(1.0, t / seconds));

        for (int y = 0; y < h; ++y) {
            uint8_t* row = &packet[16 + static_cast<size_t>(y) * w * 4];
            int dy = y - cy;
            int dy2 = dy * dy;
            for (int x = 0; x < w; ++x) {
                int index = x + y + phase;
                index %= 80;
                int base = band[index] ? 42 : 14;
                int r = base, g = base + 4, b = base + 26;  // blue-ish stripes

                if (y < 2 || y >= h - 2 || x < 2 || x >= w - 2) {
                    r = g = b = 200;  // frame border
                }
                if (y >= bar_top) {
                    if (x < filled) {
                        r = 90;
                        g = 200;
                        b = 255;
                    } else {
                        r = g = b = 30;
                    }
                }
                int dx = x - cx;
                int d2 = dx * dx + dy2;
                if (d2 < radius2) {
                    int shade = 255 - d2 * 180 / radius2;
                    r = 255;
                    g = shade;
                    b = shade / 3;
                }

                uint8_t* px = &row[static_cast<size_t>(x) * 4];
                px[0] = static_cast<uint8_t>(r);
                px[1] = static_cast<uint8_t>(g);
                px[2] = static_cast<uint8_t>(b);
                px[3] = 0xff;
            }
        }

        auto t0 = std::chrono::steady_clock::now();
        bulk_write(handle, packet.data(), packet.size(), 3000);
        double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
        ++sent;
        ++frames_since;
        transfer_sum += ms;
        worst_ms = std::max(worst_ms, ms);

        auto now = std::chrono::steady_clock::now();
        double since = std::chrono::duration<double>(now - last_report).count();
        if (since >= 1.0) {
            log_info("sent %d frames, %.1f FPS, transfer avg %.1f ms worst %.1f ms",
                     sent, frames_since / since, transfer_sum / frames_since, worst_ms);
            last_report = now;
            frames_since = 0;
            transfer_sum = 0;
            worst_ms = 0;
        }

        deadline += period;
        std::this_thread::sleep_until(deadline);
    }
    double total = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                 started)
                       .count();
    log_info("done: %d frames in %.1f s (%.1f FPS)", sent, total, sent / total);
}

// ---- speaker: UAC1 iso OUT on interface 5 alt 1, 44.1 kHz / 16 bit stereo ----

struct SpeakerMixer {
    int minimum, maximum, resolution, value;
    bool muted;
};

int mixer_get(libusb_device_handle* handle, int unit, uint8_t request) {
    uint8_t data[2] = {};
    int rc = libusb_control_transfer(handle, 0xA1, request, 0x0201, (unit << 8) | 4,
                                     data, 2, 1000);
    if (rc != 2) die("mixer read %#x failed", request);
    return static_cast<int16_t>(data[0] | data[1] << 8);
}

SpeakerMixer read_mixer(libusb_device_handle* handle, int unit) {
    SpeakerMixer mixer{};
    mixer.minimum = mixer_get(handle, unit, 0x82);
    mixer.maximum = mixer_get(handle, unit, 0x83);
    mixer.resolution = mixer_get(handle, unit, 0x84);
    mixer.value = mixer_get(handle, unit, 0x81);
    uint8_t mute = 0;
    libusb_control_transfer(handle, 0xA1, 0x81, 0x0100, (unit << 8) | 4, &mute, 1, 1000);
    mixer.muted = mute != 0;
    return mixer;
}

void write_mixer(libusb_device_handle* handle, int unit, uint16_t request, int value) {
    for (int channel = 1; channel <= 2; ++channel) {
        uint8_t data[2] = {static_cast<uint8_t>(value & 0xff),
                           static_cast<uint8_t>((value >> 8) & 0xff)};
        // Control OUT may report 0 bytes on Linux even when it succeeds.
        int rc = libusb_control_transfer(handle, 0x21, 1, request | channel,
                                         (unit << 8) | 4, data, 2, 1000);
        if (rc < 0) {
            die("mixer write %#x failed: %s", request,
                libusb_strerror(static_cast<libusb_error>(rc)));
        }
    }
}

struct PlayState {
    const uint8_t* data = nullptr;
    size_t size = 0, pos = 0;
    uint64_t fraction = 0;
    int active = 0, packets = 0, errors = 0;
};

// UAC1 needs 44 or 45 stereo frames per 1 ms packet; the accumulator does the split.
bool fill_iso(PlayState& state, libusb_transfer* transfer) {
    if (state.pos >= state.size) return false;
    state.fraction += 44100;
    size_t frames = static_cast<size_t>(state.fraction / 1000);
    state.fraction %= 1000;
    size_t length = std::min(frames * 4, state.size - state.pos);
    std::memcpy(transfer->buffer, state.data + state.pos, length);
    transfer->length = static_cast<int>(length);
    transfer->iso_packet_desc[0].length = static_cast<unsigned int>(length);
    state.pos += length;
    return true;
}

void LIBUSB_CALL iso_done(libusb_transfer* transfer) {
    auto* state = static_cast<PlayState*>(transfer->user_data);
    if (transfer->status == LIBUSB_TRANSFER_COMPLETED) {
        if (transfer->iso_packet_desc[0].status != LIBUSB_TRANSFER_COMPLETED) {
            state->errors++;
        }
        state->packets++;
    } else if (transfer->status != LIBUSB_TRANSFER_CANCELLED) {
        state->errors++;
    }
    if (fill_iso(*state, transfer)) {
        libusb_submit_transfer(transfer);
    } else {
        state->active--;
    }
}

void do_tone(libusb_device_handle* handle, double seconds, double frequency) {
    check(libusb_claim_interface(handle, 4), "claim interface 4");
    SpeakerMixer mixer = read_mixer(handle, 3);
    log_info("speaker unit 3: range %d..%d value %d (%.1f dB) mute %d", mixer.minimum,
             mixer.maximum, mixer.value, mixer.value / 256.0, mixer.muted);
    if (mixer.muted) {
        write_mixer(handle, 3, 0x0100, 0);
        log_info("unmuted speaker");
    }
    int target = mixer.minimum + (mixer.maximum - mixer.minimum) * 7 / 10;
    if (mixer.value < target) {
        write_mixer(handle, 3, 0x0200, target);
        log_info("raised speaker volume to %d (%.1f dB)", target, target / 256.0);
    }
    libusb_release_interface(handle, 4);

    const int rate = 44100, channels = 2;
    size_t frames = static_cast<size_t>(seconds * rate);
    std::vector<int16_t> pcm(frames * channels);
    for (size_t i = 0; i < frames; ++i) {
        double env = std::min({1.0, i / (rate * 0.02),
                               (static_cast<double>(frames) - 1 - i) / (rate * 0.02)});
        double v = 32767 * 0.35 * env * std::sin(2 * M_PI * frequency * i / rate);
        pcm[i * 2] = static_cast<int16_t>(v);
        pcm[i * 2 + 1] = static_cast<int16_t>(v);
    }

    check(libusb_claim_interface(handle, 5), "claim interface 5");
    check(libusb_set_interface_alt_setting(handle, 5, 1), "alt setting 1");

    PlayState state;
    state.data = reinterpret_cast<const uint8_t*>(pcm.data());
    state.size = pcm.size() * sizeof(int16_t);
    const int queue_depth = 8;
    std::vector<std::vector<uint8_t>> buffers(queue_depth, std::vector<uint8_t>(256));
    std::vector<libusb_transfer*> transfers;
    log_info("playing %.1f s of %.0f Hz stereo tone, %zu bytes PCM", seconds,
             frequency, state.size);

    auto started = std::chrono::steady_clock::now();
    for (int i = 0; i < queue_depth; ++i) {
        libusb_transfer* transfer = libusb_alloc_transfer(1);
        libusb_fill_iso_transfer(transfer, handle, 0x02, buffers[i].data(), 180, 1,
                                 iso_done, &state, 1000);
        if (!fill_iso(state, transfer)) {
            libusb_free_transfer(transfer);
            break;
        }
        transfers.push_back(transfer);
        check(libusb_submit_transfer(transfer), "submit iso");
        state.active++;
    }
    while (state.active > 0) {
        libusb_handle_events(nullptr);
    }
    double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                   started)
                         .count();

    for (libusb_transfer* transfer : transfers) libusb_free_transfer(transfer);
    libusb_set_interface_alt_setting(handle, 5, 0);
    libusb_release_interface(handle, 5);
    log_info("done: %d packets in %.2f s (%.1f pkt/s), %d packet errors", state.packets,
             elapsed, state.packets / elapsed, state.errors);
}

// ---- direct video playback: ffmpeg -> rawvideo RGBA -> panel ----

std::string shell_quote(const std::string& text) {
    std::string out = "'";
    for (char ch : text) {
        if (ch == '\'') {
            out += "'\\''";
        } else {
            out += ch;
        }
    }
    out += "'";
    return out;
}

void do_play(libusb_device_handle* handle, const std::string& path, double fps) {
    LcdInfo info = lcd_info(handle);
    const int width = info.width, height = info.height;
    const size_t frame_bytes = static_cast<size_t>(width) * height * 4;

    char command[1024];
    std::snprintf(command, sizeof(command),
                  "ffmpeg -v error -nostdin -i %s -vf "
                  "\"scale=%d:%d:force_original_aspect_ratio=decrease,"
                  "pad=%d:%d:(ow-iw)/2:(oh-ih)/2:black\" "
                  "-pix_fmt rgba -f rawvideo -",
                  shell_quote(path).c_str(), width, height, width, height);
    FILE* pipe = popen(command, "r");
    if (!pipe) die("cannot start ffmpeg");

    std::vector<uint8_t> frame(frame_bytes);
    std::vector<uint8_t> packet(16 + frame_bytes, 0);
    auto put32 = [&](size_t off, uint32_t value) {
        packet[off + 0] = value & 0xff;
        packet[off + 1] = (value >> 8) & 0xff;
        packet[off + 2] = (value >> 16) & 0xff;
        packet[off + 3] = (value >> 24) & 0xff;
    };
    put32(0, static_cast<uint32_t>(width));
    put32(4, static_cast<uint32_t>(height));
    packet[8] = 1;

    const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(1.0 / fps));
    log_info("playing %s: %dx%d RGBA at %.0f FPS", path.c_str(), width, height, fps);

    auto started = std::chrono::steady_clock::now();
    auto deadline = started;
    auto last_report = started;
    int sent = 0, dropped = 0;
    double send_sum = 0;

    while (!g_stop) {
        if (std::fread(frame.data(), 1, frame_bytes, pipe) != frame_bytes) break;
        auto now = std::chrono::steady_clock::now();
        if (now > deadline + std::chrono::milliseconds(150)) {
            ++dropped;  // decoder fell behind; skip to keep wall-clock speed
            deadline += period;
            continue;
        }
        std::memcpy(packet.data() + 16, frame.data(), frame_bytes);
        auto t0 = std::chrono::steady_clock::now();
        bulk_write(handle, packet.data(), packet.size(), 3000);
        send_sum += std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
        ++sent;

        now = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(now - last_report).count() >= 1.0) {
            log_info("sent %d frames, %.1f FPS, transfer avg %.1f ms, dropped %d",
                     sent, sent / std::chrono::duration<double>(now - started).count(),
                     send_sum / std::max(1, sent), dropped);
            last_report = now;
        }
        deadline += period;
        std::this_thread::sleep_until(deadline);
    }
    pclose(pipe);
    double total = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                 started)
                       .count();
    log_info("finished: %d frames in %.1f s (%.1f FPS), %d dropped", sent, total,
             sent / total, dropped);
}

void do_boot(const std::string& path) {
    if (open_device(VID, PID)) {        log_info("device already running");
        return;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) die("cannot open %s", path.c_str());
    std::vector<uint8_t> image((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    log_info("firmware %s: %zu bytes", path.c_str(), image.size());

    libusb_device_handle* handle = open_device(BOOT_VID, BOOT_PID);
    if (!handle) die("bootloader %04x:%04x not found", BOOT_VID, BOOT_PID);
    libusb_device* dev = libusb_get_device(handle);
    log_info("bootloader on bus %d addr %d, speed %d", libusb_get_bus_number(dev),
             libusb_get_device_address(dev), libusb_get_device_speed(dev));

    check(libusb_set_configuration(handle, 1), "set_configuration");
    if (libusb_claim_interface(handle, 0) < 0) {
        log_info("interface 0 claim failed, continuing (endpoint write may still work)");
    }

    auto started = std::chrono::steady_clock::now();
    bulk_write(handle, image.data(), image.size(), 15000);
    double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - started)
                    .count();
    log_info("sent %zu bytes in %.1f ms (%.1f MB/s)", image.size(), ms,
             image.size() / ms / 1000.0);

    libusb_close(handle);

    for (int i = 0; i < 50; ++i) {
        int rc = 0;
        if (open_device(VID, PID, &rc)) {
            log_info("device re-enumerated as %04x:%04x", VID, PID);
            return;
        }
        if (rc == LIBUSB_ERROR_ACCESS) {
            die_no_access(VID, PID);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    die("device did not come up within 10 s");
}

}  // namespace

int main(int argc, char** argv) {
    std::string cmd = argc > 1 ? argv[1] : "info";
    check(libusb_init(nullptr), "libusb_init");
    std::atexit([] { libusb_exit(nullptr); });

    if (cmd == "boot") {
        do_boot(argc > 2 ? argv[2] : DEFAULT_IMG);
        return 0;
    }

    libusb_device_handle* handle = nullptr;
    int open_error = 0;
    handle = open_device(VID, PID, &open_error);
    if (!handle) {
        if (open_error == LIBUSB_ERROR_ACCESS) die_no_access(VID, PID);
        die("G25 %04x:%04x not found, run 'boot' first", VID, PID);
    }

    if (cmd == "capture") {
        do_capture(handle, argc > 2 ? argv[2] : "capture.ppm",
                   argc > 3 ? argv[3] : "1920x1080");
        libusb_close(handle);
        return 0;
    }

    check(libusb_claim_interface(handle, LCD_INTERFACE), "claim interface 3");

    if (cmd == "animate") {
        double seconds = argc > 2 ? std::atof(argv[2]) : 10.0;
        double fps = argc > 3 ? std::atof(argv[3]) : 30.0;
        if (seconds <= 0) die("seconds must be > 0");
        if (fps <= 0 || fps > 120) die("fps must be in (0, 120]");
        std::signal(SIGINT, on_sigint);
        do_animate(handle, seconds, fps);
    } else if (cmd == "play") {
        if (argc < 3) die("usage: play <video> [fps]");
        double fps = argc > 3 ? std::atof(argv[3]) : 30.0;
        if (fps < 5 || fps > 60) die("fps must be 5..60");
        std::signal(SIGINT, on_sigint);
        do_play(handle, argv[2], fps);
    } else if (cmd == "tone") {
        double seconds = argc > 2 ? std::atof(argv[2]) : 2.0;
        double frequency = argc > 3 ? std::atof(argv[3]) : 660.0;
        if (seconds <= 0 || seconds > 30) die("seconds must be in (0, 30]");
        if (frequency < 20 || frequency > 18000) die("frequency must be 20..18000 Hz");
        do_tone(handle, seconds, frequency);
    } else if (cmd == "hid") {
        check(libusb_claim_interface(handle, 2), "claim interface 2");
        uint8_t descriptor[64] = {};
        int rc = libusb_control_transfer(handle, 0x81, 6, 0x2200, 2, descriptor,
                                         sizeof(descriptor), 1500);
        if (rc < 0) die("HID descriptor: %s", libusb_strerror(static_cast<libusb_error>(rc)));
        std::printf("HID report descriptor (%d bytes): ", rc);
        for (int i = 0; i < rc; ++i) std::printf("%02x ", descriptor[i]);
        std::printf("\n");
        uint8_t report[64] = {};
        int got = 0;
        int trc = libusb_interrupt_transfer(handle, 0x83, report, sizeof(report), &got,
                                            600);
        if (trc == 0) {
            std::printf("EP 0x83 report (%d bytes): ", got);
            for (int i = 0; i < got; ++i) std::printf("%02x ", report[i]);
            std::printf("\n");
        } else {
            log_info("EP 0x83 idle after 600 ms: %s",
                     libusb_strerror(static_cast<libusb_error>(trc)));
        }
        libusb_release_interface(handle, 2);
    } else if (cmd == "info") {
        LcdInfo info = lcd_info(handle);
        static const char* speeds[] = {"unknown", "low", "full", "high", "super",
                                       "super+"};
        int speed = libusb_get_device_speed(libusb_get_device(handle));
        std::printf("firmware %04x:%04x  lcd %ux%u orientation=%u rotation=%u brightness=%u  link=%s\n",
                    VID, PID, info.width, info.height, info.orientation,
                    info.rotation, info.brightness,
                    speed >= 0 && speed <= 5 ? speeds[speed] : "?");
    } else if (cmd == "brightness") {
        if (argc < 3) die("usage: brightness <0..254>");
        int value = std::atoi(argv[2]);
        if (value < 0 || value > 254) die("brightness must be 0..254");
        auto reply = control_read(handle, 1, static_cast<uint16_t>(value),
                                  LCD_INTERFACE, 1);
        log_info("brightness set to %d (status %u)", value, reply[0]);
    } else if (cmd == "power") {
        if (argc < 3) die("usage: power <0|1>");
        int value = std::atoi(argv[2]) ? 1 : 0;
        auto reply = control_read(handle, 2, static_cast<uint16_t>(value),
                                  LCD_INTERFACE, 1);
        log_info("display %s (status %u)", value ? "on" : "off", reply[0]);
    } else if (cmd == "image") {
        if (argc < 3) die("usage: image <file.ppm>");
        int sw = 0, sh = 0;
        std::vector<uint8_t> rgb;
        if (!read_ppm(argv[2], sw, sh, rgb)) die("cannot read PPM %s", argv[2]);
        LcdInfo info = lcd_info(handle);
        log_info("panel %ux%u, input %dx%d", info.width, info.height, sw, sh);
        auto packet = build_packet(rgb, sw, sh, info.width, info.height);
        auto started = std::chrono::steady_clock::now();
        bulk_write(handle, packet.data(), packet.size(), 3000);
        double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - started)
                        .count();
        log_info("frame %zu bytes in %.1f ms (%.1f MB/s)", packet.size(), ms,
                 packet.size() / ms / 1000.0);
    } else if (cmd == "bench") {
        int frames = argc > 2 ? std::atoi(argv[2]) : 100;
        LcdInfo info = lcd_info(handle);
        std::vector<uint8_t> rgb(static_cast<size_t>(info.width) * info.height * 3);
        for (size_t i = 0; i < rgb.size(); ++i) rgb[i] = static_cast<uint8_t>(i);
        auto packet = build_packet(rgb, info.width, info.height, info.width, info.height);
        std::vector<double> times;
        auto started = std::chrono::steady_clock::now();
        for (int i = 0; i < frames; ++i) {
            auto t0 = std::chrono::steady_clock::now();
            bulk_write(handle, packet.data(), packet.size(), 3000);
            times.push_back(std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - t0)
                                .count());
        }
        double total = std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - started)
                           .count();
        std::sort(times.begin(), times.end());
        double sum = 0;
        for (double t : times) sum += t;
        std::printf("panel %ux%u  frame %zu bytes  %d frames\n", info.width,
                    info.height, packet.size(), frames);
        std::printf("per-frame min %.2f / avg %.2f / median %.2f / max %.2f ms\n",
                    times.front(), sum / times.size(), times[times.size() / 2],
                    times.back());
        std::printf("sustained %.1f FPS, %.1f MB/s (wall clock)\n",
                    frames / total * 1000.0,
                    frames * packet.size() / total / 1000.0);
    } else {
        die("unknown command: %s (boot|info|brightness|power|image|bench|animate|play|hid|tone|capture)",
            cmd.c_str());
    }

    libusb_release_interface(handle, LCD_INTERFACE);
    libusb_close(handle);
    return 0;
}
