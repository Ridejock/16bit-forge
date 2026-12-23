// SPDX-License-Identifier: MIT
#include "frontend/video_recorder.hpp"
#include "frontend/audio.hpp"
#include "frontend/input_display.hpp"
#include "frontend/png.hpp"
#include "frontend/wav_writer.hpp"
#include "utils/logging.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace bitforge::frontend {

namespace {

constexpr size_t kMaxQueued = 8;
constexpr int kChannels = 2;

auto local_stamp(int64_t unix_seconds) -> std::string {
    const auto t = static_cast<std::time_t>(unix_seconds);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    char text[32];
    std::strftime(text, sizeof(text), "%Y%m%d_%H%M%S", &local);
    return text;
}

auto sanitize_game(std::string game) -> std::string {
    if (game.empty()) game = "game";
    for (char& c : game) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u < 32 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            c = '_';
        }
    }
    return game;
}

auto frame_name(uint64_t index) -> std::string {
    char name[32];
    std::snprintf(name, sizeof(name), "frame_%06llu.png", static_cast<unsigned long long>(index));
    return name;
}

auto copy_picture(const uint32_t* src, int src_w, int src_h, std::vector<uint32_t>& out, int& out_w, int& out_h) -> void {
    out_w = std::max(src_w, 0);
    out_h = std::max(src_h, 0);
    if (!src || out_w < 1 || out_h < 1) {
        out.clear();
        out_w = out_h = 0;
        return;
    }
    out.resize(static_cast<size_t>(out_w) * static_cast<size_t>(out_h));
    for (int y = 0; y < out_h; y++) {
        const uint32_t* row = src + static_cast<size_t>(y) * static_cast<size_t>(src_w);
        uint32_t* dst = out.data() + static_cast<size_t>(y) * static_cast<size_t>(out_w);
        for (int x = 0; x < out_w; x++) dst[x] = row[x] | 0xFF000000u;
    }
}

auto place_on_canvas(const std::vector<uint32_t>& src, int src_w, int src_h, int canvas_w, int canvas_h, std::vector<uint32_t>& out)
    -> void {
    out.assign(static_cast<size_t>(canvas_w) * static_cast<size_t>(canvas_h), 0xFF000000u);
    const int copy_w = std::min(src_w, canvas_w);
    const int copy_h = std::min(src_h, canvas_h);
    for (int y = 0; y < copy_h; y++) {
        const uint32_t* row = src.data() + static_cast<size_t>(y) * static_cast<size_t>(src_w);
        uint32_t* dst = out.data() + static_cast<size_t>(y) * static_cast<size_t>(canvas_w);
        for (int x = 0; x < copy_w; x++) dst[x] = row[x];
    }
}

auto scale_nearest(const std::vector<uint32_t>& src, int src_w, int src_h, int scale, std::vector<uint32_t>& out, int& out_w,
                   int& out_h) -> void {
    scale = std::clamp(scale, kRecordMinScale, kRecordMaxScale);
    out_w = src_w * scale;
    out_h = src_h * scale;
    if (scale == 1) {
        out = src;
        return;
    }
    out.resize(static_cast<size_t>(out_w) * static_cast<size_t>(out_h));
    for (int y = 0; y < out_h; y++) {
        const uint32_t* row = src.data() + static_cast<size_t>(y / scale) * static_cast<size_t>(src_w);
        uint32_t* dst = out.data() + static_cast<size_t>(y) * static_cast<size_t>(out_w);
        for (int x = 0; x < out_w; x++) dst[x] = row[x / scale];
    }
}

auto ffmpeg_command() -> std::string {
    return "ffmpeg -y -framerate 60000/1001 -i frame_%06d.png -i audio.wav -vf pad=ceil(iw/2)*2:ceil(ih/2)*2 "
           "-c:v libx264 -crf 18 -pix_fmt yuv420p -c:a aac out.mp4";
}

}  // namespace

VideoRecorder::VideoRecorder() = default;
VideoRecorder::~VideoRecorder() { stop(); }

auto recording_folder_name(const std::string& game, int64_t unix_seconds) -> std::string {
    return sanitize_game(game) + "_" + local_stamp(unix_seconds);
}

struct VideoRecorder::Job {
    std::vector<uint32_t> pixels;
    int width = 0;
    int height = 0;
    std::vector<int16_t> audio;
    uint64_t index = 0;
};

struct VideoRecorder::Writer {
    WavWriter wav;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Job> queue;
    std::thread thread;
    bool stop = false;
    bool busy = false;
    bool failed = false;
    std::string folder;
};

auto VideoRecorder::start(const RecordOptions& options) -> std::string {
    stop();
    error_.clear();
    scale_ = std::clamp(options.scale, kRecordMinScale, kRecordMaxScale);
    burn_input_ = options.burn_input;
    input_corner_ = options.input_corner;
    volume_ = options.volume;
    msu1_volume_ = options.msu1_volume;
    canvas_w_ = canvas_h_ = 0;
    width_ = height_ = 0;
    frames_ = 0;
    samples_ = 0;

    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::error_code ec;
    fs::create_directories(options.parent, ec);
    if (ec) return "could not create " + options.parent;
    folder_ = (fs::path(options.parent) / recording_folder_name(options.game, now)).string();
    if (fs::exists(folder_, ec)) {
        folder_ += "_" + std::to_string(now);
    }
    fs::create_directories(folder_, ec);
    if (ec) return "could not create " + folder_;

    writer_ = std::make_unique<Writer>();
    writer_->folder = folder_;
    const std::string wav_path = (fs::path(folder_) / "audio.wav").string();
    if (!writer_->wav.open(wav_path, Emulator::audio_sample_rate())) {
        writer_.reset();
        return "could not write " + wav_path;
    }
    writer_->thread = std::thread([this] { writer_loop(); });
    active_ = true;
    utils::Logger::info(utils::LogChannel::Video, "Recording gameplay to %s (%dx)", folder_.c_str(), scale_);
    return {};
}

auto VideoRecorder::stop() -> std::string {
    if (!writer_) {
        active_ = false;
        return error_;
    }
    {
        std::lock_guard lock(writer_->mutex);
        writer_->stop = true;
    }
    writer_->cv.notify_all();
    if (writer_->thread.joinable()) writer_->thread.join();
    writer_->wav.close();
    const bool failed = writer_->failed;
    writer_.reset();
    active_ = false;

    if (!folder_.empty()) {
        const std::string info_path = (fs::path(folder_) / "info.txt").string();
        std::ofstream out(info_path, std::ios::trunc);
        if (out) {
            out << "frames=" << frames_ << "\n"
                << "sample_rate=" << Emulator::audio_sample_rate() << "\n"
                << "frame_rate=" << Emulator::kNtscFrameRate << "\n"
                << "scale=" << scale_ << "\n"
                << "width=" << width_ << "\n"
                << "height=" << height_ << "\n"
                << ffmpeg_command() << "\n";
        } else if (error_.empty()) {
            error_ = "could not write " + info_path;
        }
        utils::Logger::info(utils::LogChannel::Video, "Gameplay recording stopped: %llu frames in %s",
                            static_cast<unsigned long long>(frames_), folder_.c_str());
    }
    if (failed && error_.empty()) error_ = "a recorded frame could not be written";
    folder_.clear();
    return error_;
}

auto VideoRecorder::set_volumes(int volume, int msu1_volume) -> void {
    volume_ = volume;
    msu1_volume_ = msu1_volume;
}

auto VideoRecorder::set_burn_input(bool on, Corner corner) -> void {
    burn_input_ = on;
    input_corner_ = corner;
}

auto VideoRecorder::capture(const Emulator& emu) -> void {
    if (!active_ || !writer_ || !emu.loaded()) return;

    std::vector<uint32_t> native;
    int native_w = 0;
    int native_h = 0;
    copy_picture(emu.framebuffer(), emu.width(), emu.height(), native, native_w, native_h);
    if (native_w < 1 || native_h < 1) return;

    const speedrun::FrameInput& in = emu.last_input();
    if (burn_input_) {
        int ow = 0;
        int oh = 0;
        const std::vector<uint32_t> overlay = render_input_display(in, ow, oh);
        if (!overlay.empty()) {
            const auto [x, y] = input_display_origin(ow, oh, input_corner_, native_w, native_h);
            blit_overlay(native.data(), native_w, native_h, overlay.data(), ow, oh, x, y);
        }
        for (const speedrun::PortInput& port : in.ports) {
            if (port.device != bitforge::Device::SuperScope) continue;
            const bitforge::ScopeInput scope = speedrun::scope_from(port);
            if (scope.offscreen) continue;
            const int lines = native_h > 239 ? native_h / 2 : native_h;
            const int px = scope.x * native_w / 256;
            const int py = scope.y * native_h / std::max(lines, 1);
            draw_scope_dot(native.data(), native_w, native_h, native_h, px, py);
        }
    }

    if (canvas_w_ == 0) {
        canvas_w_ = native_w;
        canvas_h_ = native_h;
        width_ = canvas_w_ * scale_;
        height_ = canvas_h_ * scale_;
    } else if (native_w > canvas_w_ || native_h > canvas_h_) {
        if (!grow_canvas(std::max(canvas_w_, native_w), std::max(canvas_h_, native_h))) return;
    }

    std::vector<uint32_t> canvas;
    place_on_canvas(native, native_w, native_h, canvas_w_, canvas_h_, canvas);

    Job job;
    scale_nearest(canvas, canvas_w_, canvas_h_, scale_, job.pixels, job.width, job.height);
    mix_sources(emu.audio_samples(), emu.msu1_samples(), volume_, msu1_volume_, job.audio);
    job.index = frames_ + 1;
    frames_++;
    samples_ += job.audio.size() / kChannels;
    enqueue(std::move(job));
}

auto VideoRecorder::wait_idle() -> void {
    std::unique_lock lock(writer_->mutex);
    writer_->cv.wait(lock, [this] { return (writer_->queue.empty() && !writer_->busy) || writer_->failed; });
}

auto VideoRecorder::grow_canvas(int width, int height) -> bool {
    wait_idle();
    if (writer_->failed) return false;
    canvas_w_ = width;
    canvas_h_ = height;
    width_ = canvas_w_ * scale_;
    height_ = canvas_h_ * scale_;
    for (uint64_t i = 1; i < frames_ + 1; i++) {
        if (!rewrite_frame(i)) {
            error_ = "could not resize an earlier recorded frame";
            utils::Logger::error(utils::LogChannel::Video, "Gameplay recording: %s", error_.c_str());
            return false;
        }
    }
    utils::Logger::info(utils::LogChannel::Video, "Gameplay recording canvas grew to %dx%d", width_, height_);
    return true;
}

auto VideoRecorder::rewrite_frame(uint64_t index) -> bool {
    const std::string path = (fs::path(folder_) / frame_name(index)).string();
    std::vector<uint32_t> pixels;
    int w = 0;
    int h = 0;
    if (!read_png(path, pixels, w, h)) return false;
    if (w == width_ && h == height_) return true;
    std::vector<uint32_t> padded;
    place_on_canvas(pixels, w, h, width_, height_, padded);
    return write_png(path, padded.data(), width_, height_);
}

auto VideoRecorder::enqueue(Job job) -> void {
    std::unique_lock lock(writer_->mutex);
    writer_->cv.wait(lock, [this] { return writer_->queue.size() < kMaxQueued || writer_->failed || writer_->stop; });
    if (writer_->failed) return;
    writer_->queue.push_back(std::move(job));
    lock.unlock();
    writer_->cv.notify_all();
}

auto VideoRecorder::writer_loop() -> void {
    Writer& w = *writer_;
    for (;;) {
        Job job;
        {
            std::unique_lock lock(w.mutex);
            w.cv.wait(lock, [&] { return !w.queue.empty() || w.stop; });
            if (w.queue.empty()) {
                if (w.stop) break;
                continue;
            }
            job = std::move(w.queue.front());
            w.queue.pop_front();
            w.busy = true;
        }
        const std::string path = (fs::path(w.folder) / frame_name(job.index)).string();
        if (!write_png(path, job.pixels.data(), job.width, job.height)) {
            std::lock_guard lock(w.mutex);
            w.failed = true;
            error_ = "could not write " + path;
            utils::Logger::error(utils::LogChannel::Video, "Gameplay recording: %s", error_.c_str());
        }
        w.wav.write(job.audio);
        w.wav.flush();
        {
            std::lock_guard lock(w.mutex);
            w.busy = false;
        }
        w.cv.notify_all();
    }
}

}  // namespace bitforge::frontend
