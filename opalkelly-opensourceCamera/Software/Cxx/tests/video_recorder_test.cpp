// Test hors materiel de VideoRecorder.h : H.264 par ffmpeg (relu par ffprobe), flux brut, CSV d'horodatages, changement de
// resolution, abandon d'images quand l'encodeur est lent (sans jamais bloquer l'appelant), panne d'ecriture, repli sans ffmpeg.
// Build : g++ -std=c++17 -I../src video_recorder_test.cpp -pthread -o video_recorder_test
#include <cassert>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "VideoRecorder.h"

using namespace okcli;
namespace fs = std::filesystem;

static std::vector<uint8_t> makeFrame(int w, int h, int n) {
    std::vector<uint8_t> f(std::size_t(w) * h * 3);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t* p = &f[(std::size_t(y) * w + x) * 3];
            p[0] = uint8_t(x + n * 3); p[1] = uint8_t(y * 2 + n); p[2] = uint8_t(n * 5);
        }
    return f;
}
static fs::path tmpDir(const char* tag) {
    fs::path d = fs::temp_directory_path() / (std::string("okvideo_") + tag + "_" + std::to_string(std::rand()));
    fs::create_directories(d);
    return d;
}
static std::string readAll(const fs::path& p) { std::ifstream f(p); std::stringstream s; s << f.rdbuf(); return s.str(); }
static int countLines(const fs::path& p) { std::ifstream f(p); std::string l; int n = 0; while (std::getline(f, l)) n++; return n; }

int main() {
    const bool haveFfmpeg = std::system("ffmpeg -version > /dev/null 2>&1") == 0 && std::system("ffprobe -version > /dev/null 2>&1") == 0;

    // ---- raw output: exact bytes + CSV + info file ---------------------------------------------------------------------------
    {
        const fs::path dir = tmpDir("raw");
        VideoRecorder rec;
        VideoRecorderOptions opt; opt.codec = "raw";
        std::string why;
        assert(rec.start(dir.string(), "okcam_t", opt, why));
        assert(rec.recording());
        const int W = 64, H = 48, N = 30;
        for (int n = 0; n < N; n++) {
            VideoSync s; s.valid = true; s.audioTs = 1000000 + n * 3332000ull; s.sofCount = 100 + n; s.sofTs = s.audioTs - 500; s.audioSeq = 7 + n;
            assert(rec.writeFrame(makeFrame(W, H, n).data(), W, H, s));
        }
        rec.stop();
        const VideoStats st = rec.stats();
        assert(st.framesWritten == N && st.framesDropped == 0 && st.error.empty() && st.parts == 1);
        const fs::path rawf = dir / "okcam_t_video.rgb24";
        assert(fs::file_size(rawf) == uint64_t(N) * W * H * 3);
        std::ifstream f(rawf, std::ios::binary);
        std::vector<uint8_t> all((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        assert(std::equal(all.begin() + std::ptrdiff_t(5 * W * H * 3), all.begin() + std::ptrdiff_t(6 * W * H * 3), makeFrame(W, H, 5).begin()));
        assert(countLines(dir / "okcam_t_video.csv") == N + 1);
        const std::string csv = readAll(dir / "okcam_t_video.csv");
        assert(csv.find("frame,host_ms,audio_ts,sof_count,sof_ts,audio_seq,part") == 0);
        assert(csv.find(",103,") != std::string::npos);          // sof_count of frame 3
        assert(readAll(dir / "okcam_t_video_info.txt").find("size: 64x48") != std::string::npos);
        fs::remove_all(dir);
    }

    // ---- H.264 through ffmpeg, read back by ffprobe --------------------------------------------------------------------------------
    if (haveFfmpeg) {
        const fs::path dir = tmpDir("h264");
        VideoRecorder rec;
        VideoRecorderOptions opt;      // codec "auto" -> h264 when libx264 is there
        std::string why;
        assert(rec.start(dir.string(), "okcam_h", opt, why));
        const int W = 320, H = 240, N = 60;
        for (int n = 0; n < N; n++) {
            // the queue (256 MiB) holds everything here; retry only if frames were dropped, and give up if the recorder stopped
            for (int tries = 0; !rec.writeFrame(makeFrame(W, H, n).data(), W, H, VideoSync()); tries++) {
                assert(rec.recording() && tries < 400);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        rec.stop();
        const VideoStats st = rec.stats();
        std::cout << "encodeur: " << st.encoder << " ecrit=" << st.framesWritten << " perdu=" << st.framesDropped << " erreur='" << st.error << "'\n";
        assert(st.error.empty() && st.framesWritten == N);
        const std::string cmd = "ffprobe -v error -count_frames -select_streams v:0 -show_entries stream=codec_name,width,height,nb_read_frames "
                                "-of default=nw=1 \"" + (dir / "okcam_h_video.mp4").string() + "\" > \"" + (dir / "probe.txt").string() + "\"";
        assert(std::system(cmd.c_str()) == 0);
        const std::string probe = readAll(dir / "probe.txt");
        std::cout << probe;
        assert(probe.find("codec_name=h264") != std::string::npos && probe.find("width=320") != std::string::npos &&
               probe.find("height=240") != std::string::npos && probe.find("nb_read_frames=60") != std::string::npos);
        fs::remove_all(dir);
    }

    // ---- the frame size changes: a new part ------------------------------------------------------------------------------------
    {
        const fs::path dir = tmpDir("parts");
        VideoRecorder rec;
        VideoRecorderOptions opt; opt.codec = "raw";
        std::string why;
        assert(rec.start(dir.string(), "okcam_p", opt, why));
        for (int n = 0; n < 5; n++) assert(rec.writeFrame(makeFrame(32, 24, n).data(), 32, 24, VideoSync()));
        for (int n = 0; n < 4; n++) assert(rec.writeFrame(makeFrame(48, 36, n).data(), 48, 36, VideoSync()));
        rec.stop();
        assert(rec.stats().parts == 2 && rec.stats().framesWritten == 9);
        assert(fs::file_size(dir / "okcam_p_video.rgb24") == 5u * 32 * 24 * 3);
        assert(fs::file_size(dir / "okcam_p_video_p01.rgb24") == 4u * 48 * 36 * 3);
        fs::remove_all(dir);
    }

    // ---- a slow encoder / disk: frames are dropped, the caller never waits -------------------------------------------------------------
    {
        struct SlowSink : IVideoSink {
            std::atomic<int>* n;
            explicit SlowSink(std::atomic<int>* c) : n(c) {}
            bool write(const uint8_t*, std::size_t, std::string&) override { std::this_thread::sleep_for(std::chrono::milliseconds(30)); ++*n; return true; }
            bool close(std::string&) override { return true; }
            std::string path() const override { return "slow"; }
        };
        std::atomic<int> written{0};
        const fs::path dir = tmpDir("slow");
        VideoRecorder rec;
        VideoRecorderOptions opt;
        opt.codec = "test";
        opt.maxQueuedBytes = 5u * 64 * 48 * 3;    // room for 5 frames
        opt.sinkFactory = [&](const std::string&, int, int, double, const std::string&, const VideoEncodeSettings&, std::string&) {
            return std::unique_ptr<IVideoSink>(new SlowSink(&written));
        };
        std::string why;
        assert(rec.start(dir.string(), "okcam_s", opt, why));
        const auto f = makeFrame(64, 48, 0);
        const auto t0 = std::chrono::steady_clock::now();
        for (int n = 0; n < 100; n++) rec.writeFrame(f.data(), 64, 48, VideoSync());
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        assert(ms < 100);                           // 100 calls while the sink needs 30 ms per frame: never blocked
        rec.stop();
        const VideoStats st = rec.stats();
        std::cout << "lent: appels en " << ms << " ms, ecrites=" << st.framesWritten << " perdues=" << st.framesDropped << "\n";
        assert(st.framesDropped > 50 && st.framesWritten >= 5 && st.framesWritten + st.framesDropped == 100);
        fs::remove_all(dir);
    }

    // ---- a failing sink stops the recording, never the caller ---------------------------------------------------------------------------
    {
        struct FailSink : IVideoSink {
            int n = 0;
            bool write(const uint8_t*, std::size_t, std::string& e) override { if (++n > 3) { e = "disk write failed (disk full?)"; return false; } return true; }
            bool close(std::string&) override { return true; }
            std::string path() const override { return "fail"; }
        };
        const fs::path dir = tmpDir("fail");
        VideoRecorder rec;
        VideoRecorderOptions opt; opt.codec = "test";
        opt.sinkFactory = [](const std::string&, int, int, double, const std::string&, const VideoEncodeSettings&, std::string&) { return std::unique_ptr<IVideoSink>(new FailSink()); };
        std::string why;
        assert(rec.start(dir.string(), "okcam_f", opt, why));
        const auto f = makeFrame(16, 16, 0);
        for (int n = 0; n < 50; n++) { rec.writeFrame(f.data(), 16, 16, VideoSync()); std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
        rec.stop();
        assert(rec.stats().error.find("disk") != std::string::npos && rec.stats().framesWritten == 3);
        assert(!rec.recording());
        fs::remove_all(dir);
    }

    // ---- ffmpeg missing: refused (no silent 190 MB/s raw file); raw only when explicitly requested ---------------------------------------------------------------------------------------------------
    {
        const fs::path dir = tmpDir("nofm");
        VideoRecorder rec;
        VideoRecorderOptions opt; opt.ffmpegPath = "/nonexistent/ffmpeg";
        std::string why;
        assert(!rec.start(dir.string(), "okcam_n", opt, why) && why.find("ffmpeg not found") == 0 && !rec.recording());
        opt.codec = "raw";
        assert(rec.start(dir.string(), "okcam_n", opt, why));
        assert(rec.codec() == "raw");
        assert(rec.writeFrame(makeFrame(16, 16, 0).data(), 16, 16, VideoSync()));
        rec.stop();
        assert(fs::exists(dir / "okcam_n_video.rgb24") && rec.stats().error.empty());
        fs::remove_all(dir);
    }

    // ---- frame divider: 1 frame out of 3, nominal rate divided, skipped frames are not "dropped" ------------------------------------------------
    {
        struct CountSink : IVideoSink {
            std::atomic<int>* n;
            bool write(const uint8_t*, std::size_t, std::string&) override { (*n)++; return true; }
            bool close(std::string&) override { return true; }
            std::string path() const override { return "count"; }
        };
        std::atomic<int> n{0}; std::atomic<double> fpsSeen{0};
        const fs::path dir = tmpDir("div");
        VideoRecorder rec;
        VideoRecorderOptions opt; opt.codec = "test"; opt.fps = 30; opt.frameDivider = 3;
        opt.sinkFactory = [&](const std::string&, int, int, double fps, const std::string&, const VideoEncodeSettings&, std::string&) {
            fpsSeen = fps; auto s = std::make_unique<CountSink>(); s->n = &n; return std::unique_ptr<IVideoSink>(std::move(s));
        };
        std::string why;
        assert(rec.start(dir.string(), "okcam_div", opt, why));
        const auto f = makeFrame(16, 16, 0);
        for (int i = 0; i < 30; i++) assert(rec.writeFrame(f.data(), 16, 16, VideoSync()));
        rec.stop();
        assert(n == 10 && rec.stats().framesWritten == 10 && rec.stats().framesDropped == 0 && fpsSeen == 10.0);
        fs::remove_all(dir);
    }

    // ---- real ffmpeg (skipped when absent): quality / picture size really change the file ----------------------------------------------------------
    if (!video_detail::ffmpegEncoders("ffmpeg").empty() && video_detail::hasEncoderList(video_detail::ffmpegEncoders("ffmpeg")) &&
        video_detail::ffmpegEncoders("ffmpeg").find("libx264") != std::string::npos) {
        auto run = [&](int crf, int scale, int divider, const char* tag, uintmax_t& size, std::string& dims) {
            const fs::path dir = tmpDir(tag);
            VideoRecorder rec;
            VideoRecorderOptions opt; opt.codec = "h264"; opt.crf = crf; opt.scalePercent = scale; opt.frameDivider = divider;
            std::string why;
            assert(rec.start(dir.string(), "okcam_q", opt, why));
            for (int n = 0; n < 24; n++) {                         // 320 x 180 moving pattern with noise
                std::vector<uint8_t> f(320 * 180 * 3);
                for (int y = 0; y < 180; y++) for (int x = 0; x < 320; x++) for (int c = 0; c < 3; c++)
                    f[(y * 320 + x) * 3 + c] = uint8_t(((x + 3 * n) * (c + 1) + y * 5) ^ ((x * 7919 + y * 104729 + n * 13 + c) >> 3 & 0x3F));
                rec.writeFrame(f.data(), 320, 180, VideoSync());
            }
            rec.stop();
            assert(rec.stats().error.empty());
            size = fs::file_size(dir / "okcam_q_video.mp4");
            FILE* p = popen(("ffprobe -v error -select_streams v:0 -show_entries stream=width,height,nb_frames -of csv=p=0 \"" + (dir / "okcam_q_video.mp4").string() + "\" 2>&1").c_str(), "r");
            char b[128] = {0}; if (p) { (void)!fgets(b, sizeof b, p); pclose(p); }
            dims = b;
            fs::remove_all(dir);
        };
        uintmax_t big, small, half, thirds; std::string d1, d2, d3, d4;
        run(18, 100, 1, "q1", big, d1); run(35, 100, 1, "q2", small, d2); run(23, 50, 1, "q3", half, d3); run(23, 100, 3, "q4", thirds, d4);
        {   // timecode, metadata and measured frame rate really reach the mp4 (read back with ffprobe)
            const double TICKS = 99.96e6, fps = 29.97, period = TICKS / fps;
            const uint64_t t0 = uint64_t(3725.4 * TICKS);                    // 01:02:05 + 0.4 s -> frame 12 of 30
            const fs::path dir = tmpDir("tc");
            VideoRecorder rec;
            VideoRecorderOptions opt; opt.codec = "h264";
            std::string why;
            assert(rec.start(dir.string(), "okcam_tc", opt, why));
            for (uint32_t k = 0; k < 24; k++) {
                std::vector<uint8_t> f(320 * 180 * 3, uint8_t(k * 9));
                VideoSync sy; sy.valid = true; sy.sofCount = 500 + k; sy.sofTs = t0 + uint64_t(period * k); sy.audioTs = sy.sofTs; sy.audioSeq = k;
                rec.writeFrame(f.data(), 320, 180, sy);
            }
            rec.stop();
            assert(rec.stats().error.empty() && rec.stats().timecode == "01:02:05:12");
            const std::string mp4 = (dir / "okcam_tc_video.mp4").string();
            auto probe = [&](const std::string& args) {
                FILE* p = popen(("ffprobe -v error " + args + " \"" + mp4 + "\" 2>&1").c_str(), "r");
                std::string out; char b[256]; while (p && fgets(b, sizeof b, p)) out += b; if (p) pclose(p); return out; };
            const std::string tags = probe("-show_entries stream_tags=timecode:format_tags=comment -of default=nw=1");
            const std::string rate = probe("-select_streams v:0 -show_entries stream=avg_frame_rate -of csv=p=0");
            std::cout << "mp4: " << tags << "frame rate " << rate;
            assert(tags.find("TAG:timecode=01:02:05:12") != std::string::npos);
            assert(tags.find("fpga_tick_hz=99960000") != std::string::npos && tags.find("first_frame_sof=500;") != std::string::npos);
            int num = 0, den = 1; std::sscanf(rate.c_str(), "%d/%d", &num, &den);
            assert(std::fabs(double(num) / den - fps) < 0.01);                  // 29.97 and not 30
            fs::remove_all(dir);
        }
        std::cout << "h264 crf18 " << big << " B (" << d1 << ") crf35 " << small << " B  50% " << half << " B (" << d3 << ")  1/3 frames " << thirds << " B (" << d4 << ")\n";
        assert(small < big / 2);                                   // quality 35 is much smaller than 18
        assert(d1.rfind("320,180", 0) == 0 && d3.rfind("160,90", 0) == 0);   // 50 % picture: half the width and height
        assert(d4.find(",8") != std::string::npos);                // 24 frames / 3 = 8 recorded
    }

    // ---- time: measured frame rate, start timecode, metadata, dropped frames replaced by copies ----------------------------------------------------
    {
        struct Rec : IVideoSink {
            std::atomic<int>* n; std::mutex* mx; std::vector<int>* sizes;
            bool write(const uint8_t*, std::size_t b, std::string&) override { (*n)++; std::lock_guard<std::mutex> l(*mx); sizes->push_back(int(b)); return true; }
            bool close(std::string&) override { return true; }
            std::string path() const override { return "rec"; }
        };
        const double TICK = 99.96e6, realFps = 29.97, period = TICK / realFps;
        const uint64_t t0 = uint64_t(123.5 * TICK);                    // the clock reads 00:02:03.5 at the first frame start
        auto syncOf = [&](uint32_t k) { VideoSync s; s.valid = true; s.sofCount = 100 + k; s.sofTs = t0 + uint64_t(period * k); s.audioTs = s.sofTs + 5000; s.audioSeq = k; return s; };
        {   // measured rate (29.97, not the nominal 30), timecode of the first frame, metadata
            std::atomic<int> n{0}; std::mutex mx; std::vector<int> sizes;
            double fpsSeen = 0; VideoEncodeSettings encSeen;
            const fs::path dir = tmpDir("time");
            VideoRecorder rec;
            VideoRecorderOptions opt; opt.codec = "test"; opt.fps = 30; opt.latencyFrames = 0;
            opt.sinkFactory = [&](const std::string&, int, int, double fps, const std::string&, const VideoEncodeSettings& e, std::string&) {
                fpsSeen = fps; encSeen = e; auto s = std::make_unique<Rec>(); s->n = &n; s->mx = &mx; s->sizes = &sizes; return std::unique_ptr<IVideoSink>(std::move(s)); };
            std::string why;
            assert(rec.start(dir.string(), "okcam_time", opt, why));
            const auto f = makeFrame(16, 16, 0);
            for (uint32_t k = 0; k < 20; k++) rec.writeFrame(f.data(), 16, 16, syncOf(k));
            rec.stop();
            std::cout << "fps mesure " << fpsSeen << ", timecode " << encSeen.timecode << "\n" << encSeen.comment << "\n";
            assert(std::fabs(fpsSeen - realFps) < 0.001);                       // measured on the frame starts
            assert(encSeen.timecode == "00:02:03:15");                          // 123.5 s at 30 frames per timecode second
            assert(encSeen.comment.find("fpga_tick_hz=99960000") != std::string::npos && encSeen.comment.find("first_frame_sof=100;") != std::string::npos);
            assert(rec.stats().fps == fpsSeen && rec.stats().timecode == "00:02:03:15" && n == 20);
            // latency: the first frame started 3 frame starts before the latest known one
            VideoRecorder rec2; opt.latencyFrames = 3;
            assert(rec2.start(dir.string(), "okcam_time2", opt, why));
            for (uint32_t k = 0; k < 20; k++) rec2.writeFrame(f.data(), 16, 16, syncOf(k));
            rec2.stop();
            assert(encSeen.comment.find("first_frame_sof=97;") != std::string::npos && encSeen.comment.find("latency_frames=3") != std::string::npos);
            assert(encSeen.timecode == "00:02:03:11");                          // 123.5 - 3 / 29.97 = 123.3999 s -> 0.3999 s = frame 11 of 30
            fs::remove_all(dir);
        }
        {   // no audio timebase: nominal rate, no timecode, no waiting for the measurement
            std::atomic<int> n{0}; std::mutex mx; std::vector<int> sizes; VideoEncodeSettings encSeen; double fpsSeen = 0;
            const fs::path dir = tmpDir("notime");
            VideoRecorder rec; VideoRecorderOptions opt; opt.codec = "test"; opt.fps = 30;
            opt.sinkFactory = [&](const std::string&, int, int, double fps, const std::string&, const VideoEncodeSettings& e, std::string&) {
                fpsSeen = fps; encSeen = e; auto s = std::make_unique<Rec>(); s->n = &n; s->mx = &mx; s->sizes = &sizes; return std::unique_ptr<IVideoSink>(std::move(s)); };
            std::string why;
            const auto t0w = std::chrono::steady_clock::now();
            assert(rec.start(dir.string(), "okcam_nt", opt, why));
            const auto f = makeFrame(16, 16, 0);
            for (int k = 0; k < 3; k++) rec.writeFrame(f.data(), 16, 16, VideoSync());
            rec.stop();
            assert(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0w).count() < 0.3);
            assert(fpsSeen == 30.0 && encSeen.timecode.empty() && encSeen.comment.empty() && n == 3);
            fs::remove_all(dir);
        }
        {   // dropped frames (queue full) are replaced by copies of the previous one: the CSV says which
            struct SlowRec : IVideoSink {
                std::atomic<int>* n;
                bool write(const uint8_t*, std::size_t, std::string&) override { std::this_thread::sleep_for(std::chrono::milliseconds(20)); (*n)++; return true; }
                bool close(std::string&) override { return true; }
                std::string path() const override { return "slow"; }
            };
            std::atomic<int> n{0};
            const fs::path dir = tmpDir("hold");
            VideoRecorder rec; VideoRecorderOptions opt; opt.codec = "test"; opt.fps = 30; opt.maxQueuedBytes = 4u * 64 * 48 * 3; opt.holdDropped = 5;
            opt.sinkFactory = [&](const std::string&, int, int, double, const std::string&, const VideoEncodeSettings&, std::string&) {
                auto s = std::make_unique<SlowRec>(); s->n = &n; return std::unique_ptr<IVideoSink>(std::move(s)); };
            std::string why;
            assert(rec.start(dir.string(), "okcam_hold", opt, why));
            const auto f = makeFrame(64, 48, 0);
            for (uint32_t k = 0; k < 60; k++) { rec.writeFrame(f.data(), 64, 48, syncOf(k)); std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
            rec.stop();
            const VideoStats st = rec.stats();
            std::cout << "tenus: ecrites " << st.framesWritten << " (dont copies " << st.framesHeld << "), abandonnees " << st.framesDropped << "\n";
            assert(st.framesDropped > 10 && st.framesHeld > 0 && st.framesHeld <= st.framesDropped && "values above");
            assert(st.framesWritten == (60 - st.framesDropped) + st.framesHeld && uint64_t(n) == st.framesWritten);
            std::ifstream csv(dir / "okcam_hold_video.csv");
            std::string line; std::getline(csv, line);
            assert(line == "frame,host_ms,audio_ts,sof_count,sof_ts,audio_seq,part,dup");
            uint64_t dups = 0, rows = 0; long last = -1;
            while (std::getline(csv, line)) {
                std::vector<std::string> c; std::stringstream ss(line); std::string x; while (std::getline(ss, x, ',')) c.push_back(x);
                assert(c.size() == 8 && std::stoul(c[0]) == rows);
                rows++; if (c[7] == "1") dups++;
                assert(std::stol(c[3]) >= last);                                 // sof_count never goes back; copies continue after the previous frame
                last = std::stol(c[3]);
            }
            assert(rows == st.framesWritten && dups == st.framesHeld);
            fs::remove_all(dir);
        }
    }

    // ---- slow ffmpeg probe: start() does not wait for it (the application used to freeze for seconds on Windows) -------------------------
#ifndef _WIN32
    {
        const fs::path dir = tmpDir("slowprobe");
        auto script = [&](const char* name, const char* encoders) {
            const fs::path f = dir / name;
            std::ofstream(f) << "#!/bin/sh\ncase \"$*\" in *-encoders*) sleep 1; echo Encoders:; echo \" V..... " << encoders << "\";;\n*) cat > /dev/null;; esac\n";
            fs::permissions(f, fs::perms::owner_all);
            return f.string();
        };
        for (const bool good : {true, false}) {
            VideoRecorder rec;
            VideoRecorderOptions opt;
            opt.ffmpegPath = script(good ? "ffgood" : "ffbad", good ? "libx264" : "nothing");
            std::string why;
            const auto t0 = std::chrono::steady_clock::now();
            assert(rec.start((dir / "out").string(), "slow", opt, why));
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            assert(ms < 600);                                  // the probe takes 1 s: start() returned long before
            for (int i = 0; i < 3; i++) rec.writeFrame(makeFrame(16, 16, i).data(), 16, 16, VideoSync());
            rec.stop();
            if (good) assert(rec.stats().error.empty() && rec.stats().framesWritten == 3 && rec.codec() == "h264");
            else assert(rec.stats().error.find("no usable") != std::string::npos);
        }
        fs::remove_all(dir);
    }
#endif

    // ---- unusable folder / disk-space helper ---------------------------------------------------------------------------------------------------
    {
        VideoRecorder rec;
        std::string why;
        assert(!rec.start("/proc/forbidden/dir", "x", VideoRecorderOptions(), why) && !why.empty());
        assert(videoDiskSpaceOk(fs::temp_directory_path().string(), "h264", why) || !why.empty());
    }

    std::cout << "TOUS LES TESTS OK\n";
    return 0;
}
