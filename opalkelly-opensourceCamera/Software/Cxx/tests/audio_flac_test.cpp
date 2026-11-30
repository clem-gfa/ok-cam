// Test de AudioFlac.h : decoupage des 64 voies en 8 fichiers de 8, aller-retour sans perte avec un vrai ffmpeg (ignore si absent),
// enregistrement complet par AudioCapture (segments, CSV, pas de WAV), 16 et 24 bits.
// Build : g++ -std=c++17 -I../src audio_flac_test.cpp -pthread -o audio_flac_test
#include <cassert>
#include <cmath>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>

#include "AudioFlac.h"

using namespace okcli;
namespace fs = std::filesystem;

static fs::path tmpDir(const char* tag) {
    fs::path d = fs::temp_directory_path() / (std::string("okflac_") + tag + "_" + std::to_string(std::rand()));
    fs::create_directories(d);
    return d;
}
// raw 32-bit little-endian samples of an 8-channel FLAC file decoded by ffmpeg (24-bit data left-justified in 32 bits)
static std::vector<int32_t> decode(const fs::path& f, int* channels = nullptr) {
    const std::string cmd = "ffmpeg -v error -i \"" + f.string() + "\" -f s32le -";
    FILE* p = popen(cmd.c_str(), "r");
    std::vector<int32_t> v; int32_t b[4096];
    std::size_t n;
    while (p && (n = fread(b, 4, 4096, p)) > 0) v.insert(v.end(), b, b + n);
    if (p) pclose(p);
    (void)channels;
    return v;
}
static int32_t sample(uint64_t i, int c) {            // 24-bit signed test signal: a tone per channel + noise, deterministic
    uint32_t h = uint32_t(i * 2654435761u + c * 40503u); h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
    const double tone = 300000.0 * std::sin(2 * 3.14159265358979 * (900.0 + 37.0 * c) * double(i) / 189318.0);
    return int32_t(tone) + int32_t(h % 4001) - 2000;
}

int main() {
    // ---- channel split
    {
        const std::size_t frames = 5;
        for (int bytes : {2, 3}) {
            std::vector<uint8_t> in(frames * 64 * bytes);
            for (std::size_t i = 0; i < frames; i++) for (int c = 0; c < 64; c++) for (int b = 0; b < bytes; b++) in[(i * 64 + std::size_t(c)) * bytes + std::size_t(b)] = uint8_t(c * 3 + i * 7 + b);
            std::vector<uint8_t> out[kFlacFiles];
            flacSplitChannels(in.data(), frames, bytes, out);
            for (int g = 0; g < kFlacFiles; g++) {
                assert(out[g].size() == frames * 8 * std::size_t(bytes));
                for (std::size_t i = 0; i < frames; i++) for (int k = 0; k < 8; k++) for (int b = 0; b < bytes; b++)
                    assert(out[g][(i * 8 + std::size_t(k)) * bytes + std::size_t(b)] == uint8_t((g * 8 + k) * 3 + i * 7 + b));
            }
        }
    }
    if (!ffmpegFlacProblem("").empty()) { std::cout << "ffmpeg / FLAC absent: aller-retour ignore\nTOUS LES TESTS OK\n"; return 0; }

    // ---- lossless round trip through the 8 encoders, written in odd-sized pieces
    {
        const fs::path dir = tmpDir("rt");
        const std::size_t N = 189318;                       // 1 s
        std::vector<uint8_t> pcm(N * 192);
        for (std::size_t i = 0; i < N; i++) for (int c = 0; c < 64; c++) { const uint32_t v = uint32_t(sample(i, c)) & 0xFFFFFF; uint8_t* d = &pcm[(i * 64 + std::size_t(c)) * 3]; d[0] = uint8_t(v); d[1] = uint8_t(v >> 8); d[2] = uint8_t(v >> 16); }
        {
            AudioFlacParams p; p.base = (dir / "okcam_rt_000").string(); p.sampleRate = 189318; p.bits = 24; p.timeReference = 123456; p.originationDate = "2026-11-26";
            FlacFanoutSink sink(p, "ffmpeg");
            std::size_t pos = 0; const std::size_t cuts[] = {1, 21, 5461, 3, 977, 4096};
            for (int k = 0; pos < N; k++) { const std::size_t m = std::min(N - pos, cuts[k % 6]); sink.write(&pcm[pos * 192], m * 192); pos += m; }
            sink.close();
        }
        std::uintmax_t total = 0;
        for (int g = 0; g < 8; g++) {
            char nm[64]; std::snprintf(nm, sizeof nm, "okcam_rt_000_ch%02d-%02d.flac", g * 8 + 1, g * 8 + 8);
            assert(fs::exists(dir / nm)); total += fs::file_size(dir / nm);
            const auto dec = decode(dir / nm);
            assert(dec.size() == N * 8);
            for (std::size_t i = 0; i < N; i += 13) for (int k = 0; k < 8; k++) assert((dec[i * 8 + std::size_t(k)] >> 8) == sample(i, g * 8 + k));    // bit exact
        }
        FILE* p = popen(("ffprobe -v error -show_entries stream=channels,sample_rate,bits_per_raw_sample:format_tags=time_reference -of default=nw=1 \"" + (dir / "okcam_rt_000_ch09-16.flac").string() + "\" 2>&1").c_str(), "r");
        std::string info; char b[200]; while (p && fgets(b, sizeof b, p)) info += b; if (p) pclose(p);
        std::cout << "flac: 8 files, " << total / 1024 << " KiB for " << pcm.size() / 1024 << " KiB of PCM (" << 100.0 * double(total) / double(pcm.size()) << " %)\n" << info;
        assert(info.find("channels=8") != std::string::npos && info.find("sample_rate=189318") != std::string::npos &&
               info.find("bits_per_raw_sample=24") != std::string::npos && info.find("TAG:time_reference=123456") != std::string::npos);
        assert(total < pcm.size());
        if (std::system("flac --version > /dev/null 2>&1") == 0)            // the reference decoder (libFLAC) accepts the files too (32nd-order prediction)
            for (int g = 0; g < 8; g++) {
                char nm[64]; std::snprintf(nm, sizeof nm, "okcam_rt_000_ch%02d-%02d.flac", g * 8 + 1, g * 8 + 8);
                assert(std::system(("flac -t -s \"" + (dir / nm).string() + "\" 2>/dev/null").c_str()) == 0);
            }
        fs::remove_all(dir);
    }
    // ---- the worst case for frame size: full-range 24-bit noise (incompressible, biggest frames) must be readable by ffmpeg's own FLAC reader
    //      (a 16384-sample block, ffmpeg's default at these rates, made ffmpeg return no audio at all for such files)
    {
        const fs::path dir = tmpDir("noise");
        const std::size_t N = 189318;
        std::vector<uint8_t> pcm(N * 192);
        std::mt19937 rng(11);
        for (auto& b : pcm) b = uint8_t(rng());
        {
            AudioFlacParams p; p.base = (dir / "n_000").string(); p.sampleRate = 189318; p.bits = 24;
            FlacFanoutSink sink(p, "ffmpeg");
            for (std::size_t pos = 0; pos < N; pos += 4096) sink.write(&pcm[pos * 192], std::min<std::size_t>(4096, N - pos) * 192);
            sink.close();
        }
        for (int g = 0; g < 8; g++) {
            char nm[64]; std::snprintf(nm, sizeof nm, "n_000_ch%02d-%02d.flac", g * 8 + 1, g * 8 + 8);
            const auto dec = decode(dir / nm);
            assert(dec.size() == N * 8);                                              // ffmpeg reads every frame
            for (std::size_t i = 0; i < N; i += 101) for (int k = 0; k < 8; k++) {
                const uint8_t* d = &pcm[(i * 64 + std::size_t(g * 8 + k)) * 3];
                const int32_t want = (int32_t(uint32_t(d[0]) | uint32_t(d[1]) << 8 | uint32_t(d[2]) << 16) << 8) >> 8;
                assert((dec[i * 8 + std::size_t(k)] >> 8) == want);
            }
        }
        fs::remove_all(dir);
    }
    // ---- AudioCapture: segments, CSV, no WAV, 24 and 16 bit
    {
        struct Pipe : IAudioPipe {
            std::deque<std::vector<uint8_t>> q;
            uint32_t available() override { return uint32_t(q.size() * kAudioPacketBytes / 4); }
            void read(uint8_t* b, std::size_t n) override { for (std::size_t i = 0; i < n / kAudioPacketBytes; i++) { std::memcpy(b + i * kAudioPacketBytes, q.front().data(), kAudioPacketBytes); q.pop_front(); } }
        };
        const std::size_t NS = 21, NP = 400;                // 8400 frames: 3 segments of 0.02 s = 3786 frames
        for (const int bits : {24, 16}) {
            const fs::path dir = tmpDir("cap");
            Pipe pipe;
            for (std::size_t q = 0; q < NP; q++) {
                std::vector<uint8_t> p(kAudioPacketBytes, 0);
                auto put32 = [&](std::size_t w, uint32_t x) { for (int i = 0; i < 4; i++) p[4 * w + std::size_t(i)] = uint8_t(x >> (8 * i)); };
                put32(0, kAudioMagic); put32(1, uint32_t(q)); put32(2, uint32_t(1000000 + q * NS * 528)); put32(4, uint32_t(NS));
                for (std::size_t i = 0; i < NS; i++) for (int c = 0; c < 64; c++) {
                    const uint32_t v = uint32_t(sample(q * NS + i, c)) & 0xFFFFFF; uint8_t* d = &p[32 + i * 192 + std::size_t(c) * 3]; d[0] = uint8_t(v); d[1] = uint8_t(v >> 8); d[2] = uint8_t(v >> 16); }
                pipe.q.push_back(std::move(p));
            }
            AudioCaptureOptions opt; opt.maxPacketsPerRead = 32; opt.segmentSeconds = 0.02;
            AudioCapture cap(pipe, opt);
            cap.reset();
            AudioRecordFormat fmt; fmt.bits = bits; fmt.flac = true;
            cap.startRecording(dir.string(), "okcam_cap", defaultAudioSinkFactory(), fmt, defaultAudioFlacFactory(""));
            while (cap.pump() > 0) {}
            cap.stopRecording();
            assert(cap.recordError().empty() && cap.stats().segments == 3);
            int wavs = 0, flacs = 0, csvs = 0;
            for (auto& e : fs::directory_iterator(dir)) { const auto x = e.path().extension(); wavs += x == ".wav"; flacs += x == ".flac"; csvs += x == ".csv"; }
            std::cout << "AudioCapture FLAC " << bits << " bit: " << flacs << " flac, " << csvs << " csv, " << wavs << " wav\n";
            assert(wavs == 0 && flacs == 24 && csvs == 3);
            // the first segment, channel 37 (file 5, k = 4): the samples of the signal, in order (16 bit: the 24-bit value rounded)
            const auto dec = decode(dir / "okcam_cap_000_ch33-40.flac");
            const std::size_t frames = dec.size() / 8;
            assert(frames >= 3700 && frames <= 3900);       // 181 packets of 21 frames = 3801 (the segment closes at a packet boundary)
            for (std::size_t i = 0; i < frames; i += 7) {
                const int32_t want = sample(i, 36);
                const int32_t got = dec[i * 8 + 4] >> (bits == 24 ? 8 : 16);
                if (bits == 24) assert(got == want);
                else assert(std::llabs(((long long)got << 8) - want) <= 128);           // rounded to 16 bit: within half a step (128) of the 24-bit value
            }
            {   // the monitor of the Encoders window: the 3 segments, 8 encoders each, all done, with their sizes
                const auto ws = cap.writerStatus();
                assert(!ws.recording && ws.encoders.size() == 3);
                for (const auto& m : ws.encoders) {
                    const auto sn = m->snapshot();
                    assert(sn.rows.size() == 8 && sn.finished && sn.title.rfind("segment ", 0) == 0);
                    for (const auto& r : sn.rows) {
                        assert(r.state == "done" && r.bytesIn > 5000 && r.bytesOut > 1000 && (r.bytesIn < 50000 || r.bytesOut < r.bytesIn) && r.name.rfind("ch", 0) == 0);
                    }
                }
            }
            std::ifstream csv(dir / "okcam_cap_000.csv"); std::string line; std::getline(csv, line);
            assert(line == "seq,ts,first_frame,video_frames,video_ts,lost_before");
            fs::remove_all(dir);
        }
        {   // a FLAC format without a factory is refused; so is a missing ffmpeg
            Pipe pipe; AudioCapture cap(pipe); AudioRecordFormat fmt; fmt.flac = true;
            bool threw = false;
            try { cap.startRecording(fs::temp_directory_path().string(), "x", defaultAudioSinkFactory(), fmt); } catch (const std::invalid_argument&) { threw = true; }
            assert(threw);
            assert(!ffmpegFlacProblem("/nonexistent/ffmpeg").empty());
        }
        {   // the encoders cannot start (the sink is created by the writer thread): the recording stops with a clear error, nothing crashes
            const fs::path dir = tmpDir("nostart");
            Pipe pipe;
            for (std::size_t q = 0; q < 50; q++) {
                std::vector<uint8_t> p(kAudioPacketBytes, 0);
                auto put32 = [&](std::size_t w, uint32_t x) { for (int i = 0; i < 4; i++) p[4 * w + std::size_t(i)] = uint8_t(x >> (8 * i)); };
                put32(0, kAudioMagic); put32(1, uint32_t(q)); put32(4, uint32_t(NS));
                pipe.q.push_back(std::move(p));
            }
            AudioCapture cap(pipe);
            cap.reset();
            AudioRecordFormat fmt; fmt.flac = true;
            cap.startRecording(dir.string(), "x", defaultAudioSinkFactory(), fmt, defaultAudioFlacFactory("/nonexistent/ffmpeg"));
            while (cap.pump() > 0) {}
            cap.stopRecording();
            assert(cap.recordError().find("cannot start") != std::string::npos);
            const auto ws = cap.writerStatus();
            assert(ws.encoders.size() == 1);
            const auto sn = ws.encoders[0]->snapshot();
            assert(sn.rows.size() == 8 && sn.finished);                                          // 8 rows, all in error: the Encoders window shows it
            for (const auto& r : sn.rows) assert(r.state == "error");
            fs::remove_all(dir);
        }
    }
    std::cout << "TOUS LES TESTS OK\n";
    return 0;
}
