// Audit du flux d'enregistrement audio de bout en bout : paquets -> AudioCapture -> WAV / 8 FLAC (24 bit, 16 bit, decimation), tous les
// canaux, tous les segments, comparaison bit a bit avec le signal injecte, detection de voies plates, paquets perdus, courts arrets.
// Chaque voie recoit un signal different (tonalite propre + bruit) : une voie permutee, tronquee ou a zero est detectee.
// Build : g++ -std=c++17 -O2 -I../src audio_record_audit.cpp -pthread -o audio_record_audit
#include <cassert>
#include <cmath>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <thread>

#include "AudioFlac.h"

using namespace okcli;
namespace fs = std::filesystem;
static const std::size_t NS = 21;

static int32_t sampleOf(uint64_t i, int c) {            // 24-bit signed: tone of channel c + noise, never flat
    uint32_t h = uint32_t(i * 2654435761u + uint32_t(c) * 40503u); h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
    return int32_t(300000.0 * std::sin(2 * 3.14159265358979 * (900.0 + 37.0 * c) * double(i) / 189318.0)) + int32_t(h % 4001) - 2000;
}
struct Pipe : IAudioPipe {
    std::deque<std::vector<uint8_t>> q;
    uint32_t available() override { return uint32_t(q.size() * kAudioPacketBytes / 4); }
    void read(uint8_t* b, std::size_t n) override { for (std::size_t i = 0; i < n / kAudioPacketBytes; i++) { std::memcpy(b + i * kAudioPacketBytes, q.front().data(), kAudioPacketBytes); q.pop_front(); } }
};
static std::vector<uint8_t> packet(std::size_t seq, std::size_t firstSample) {
    std::vector<uint8_t> p(kAudioPacketBytes, 0);
    auto put32 = [&](std::size_t w, uint32_t x) { for (int i = 0; i < 4; i++) p[4 * w + std::size_t(i)] = uint8_t(x >> (8 * i)); };
    put32(0, kAudioMagic); put32(1, uint32_t(seq)); put32(2, uint32_t(1000000 + firstSample * 528)); put32(4, uint32_t(NS));
    for (std::size_t i = 0; i < NS; i++) for (int c = 0; c < 64; c++) {
        const uint32_t v = uint32_t(sampleOf(firstSample + i, c)) & 0xFFFFFF; uint8_t* d = &p[32 + i * 192 + std::size_t(c) * 3]; d[0] = uint8_t(v); d[1] = uint8_t(v >> 8); d[2] = uint8_t(v >> 16); }
    return p;
}
static std::vector<int32_t> decodeFlac(const fs::path& f) {      // 24-bit values (ffmpeg returns them left-justified in 32 bits)
    FILE* p = popen(("ffmpeg -v error -i \"" + f.string() + "\" -f s32le -").c_str(), "r");
    std::vector<int32_t> v; int32_t b[8192]; std::size_t n;
    while (p && (n = fread(b, 4, 8192, p)) > 0) v.insert(v.end(), b, b + n);
    if (p) pclose(p);
    return v;
}

struct Result { std::size_t segments = 0; std::uint64_t frames = 0; std::set<int> flat; };

// Records `total` frames (with packets `drop` removed), then reads everything back. Returns the flat channels found.
static Result runCase(const char* name, bool flac, int bits, int dec, std::size_t totalPackets, double segSeconds, const std::set<std::size_t>& drop) {
    const fs::path dir = fs::temp_directory_path() / (std::string("okaudit_") + name + std::to_string(std::rand()));
    fs::create_directories(dir);
    Pipe pipe;
    AudioCaptureOptions opt; opt.maxPacketsPerRead = 32; opt.segmentSeconds = segSeconds;
    AudioCapture cap(pipe, opt);
    cap.reset();
    AudioRecordFormat fmt; fmt.bits = bits; fmt.decimation = dec; fmt.flac = flac;
    cap.startRecording(dir.string(), "a", defaultAudioSinkFactory(), fmt, flac ? defaultAudioFlacFactory("") : nullptr);
    // packets arrive progressively (600 per step = 67 ms of audio per 25 ms) like from the device: FLAC encoders are not faster than real time here
    for (std::size_t q = 0; q < totalPackets;) {
        for (std::size_t k = 0; k < 600 && q < totalPackets; k++, q++) if (!drop.count(q)) pipe.q.push_back(packet(q, q * NS));
        while (cap.pump() > 0) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    while (cap.pump() > 0) {}
    cap.stopRecording();
    if (!cap.recordError().empty()) std::cerr << name << ": RECORD ERROR: " << cap.recordError() << "\n";
    assert(cap.recordError().empty());
    Result r; r.segments = cap.stats().segments;
    const uint64_t bps = uint64_t(bits / 8);
    uint64_t globalFrame = 0;                            // input frames before the segment (at the input rate)
    std::vector<int> nonFlat(64, 0);
    for (std::size_t sg = 0; sg < r.segments; sg++) {
        char base[32]; std::snprintf(base, sizeof base, "a_%03zu", sg);
        std::vector<std::vector<int32_t>> ch(64);       // 24-bit values per channel (file rate)
        std::size_t frames = 0;
        if (flac) {
            for (int g = 0; g < 8; g++) {
                char nm[64]; std::snprintf(nm, sizeof nm, "%s_ch%02d-%02d.flac", base, g * 8 + 1, g * 8 + 8);
                assert(fs::exists(dir / nm));
                const auto dec32 = decodeFlac(dir / nm);
                assert(dec32.size() % 8 == 0);
                const std::size_t n = dec32.size() / 8;
                if (g == 0) frames = n; else assert(n == frames);          // the 8 files of a segment have the same length
                for (int k = 0; k < 8; k++) { ch[std::size_t(g * 8 + k)].resize(n); for (std::size_t i = 0; i < n; i++) ch[std::size_t(g * 8 + k)][i] = dec32[i * 8 + std::size_t(k)] >> (bits == 24 ? 8 : 16); }
            }
        } else {
            std::ifstream f(dir / (std::string(base) + ".wav"), std::ios::binary);
            std::vector<uint8_t> buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            frames = (buf.size() - kWavHeaderBytes) / (64 * bps);
            for (int c = 0; c < 64; c++) { ch[std::size_t(c)].resize(frames); for (std::size_t i = 0; i < frames; i++) {
                const uint8_t* d = &buf[kWavHeaderBytes + (i * 64 + std::size_t(c)) * bps];
                ch[std::size_t(c)][i] = bits == 24 ? (int32_t(uint32_t(d[0]) | uint32_t(d[1]) << 8 | uint32_t(d[2]) << 16) << 8) >> 8 : int32_t(int16_t(uint16_t(d[0] | d[1] << 8))); } }
        }
        r.frames += frames;
        for (int c = 0; c < 64; c++) {
            int32_t mn = INT32_MAX, mx = INT32_MIN;
            for (int32_t v : ch[std::size_t(c)]) { mn = std::min(mn, v); mx = std::max(mx, v); }
            if (mx - mn > (bits == 24 ? 1000 : 4)) nonFlat[std::size_t(c)]++;
        }
        if (dec == 1) {
            // sample-exact check of every channel against the injected signal (24 bit: equal, 16 bit: nearest multiple of 256), skipping lost stretches (zeros)
            std::size_t checked = 0;
            for (std::size_t i = 0; i < frames; i++) {
                const uint64_t g = globalFrame + i;
                if (drop.count(g / NS)) { for (int c = 0; c < 64; c++) assert(ch[std::size_t(c)][i] == 0); continue; }      // lost packet: silence
                for (int c = 0; c < 64; c++) {
                    const int32_t want = sampleOf(g, c), got = ch[std::size_t(c)][i];
                    if (bits == 24) { if (got != want) { std::cerr << name << ": segment " << sg << " channel " << c + 1 << " frame " << i << ": " << got << " != " << want << "\n"; std::abort(); } }
                    else assert(std::llabs(((long long)got << 8) - want) <= 128);
                }
                checked++;
            }
            assert(checked > frames / 2);
        }
        globalFrame += frames * uint64_t(dec);
    }
    for (int c = 0; c < 64; c++) if (!nonFlat[std::size_t(c)]) r.flat.insert(c + 1);
    std::cout << name << ": " << r.segments << " segments, " << r.frames << " frames per channel, flat channels: " << r.flat.size() << "\n";
    fs::remove_all(dir);
    return r;
}

int main() {
    const bool haveFlac = ffmpegFlacProblem("").empty();
    const std::size_t NP = 3 * 9000;                      // 27000 packets = 3 s of audio, several segments
    for (const bool flac : {false, true}) {
        if (flac && !haveFlac) { std::cout << "ffmpeg / FLAC absent: FLAC cases skipped\n"; continue; }
        assert(runCase(flac ? "flac24" : "wav24", flac, 24, 1, NP, 0.6, {}).flat.empty());
        assert(runCase(flac ? "flac16" : "wav16", flac, 16, 1, NP, 0.6, {}).flat.empty());
        assert(runCase(flac ? "flac24dec2" : "wav24dec2", flac, 24, 2, NP, 0.6, {}).flat.empty());
        assert(runCase(flac ? "flac24lost" : "wav24lost", flac, 24, 1, NP, 0.6, {700, 701, 702, 5000, 12345, 12346}).flat.empty());
    }
    std::cout << "TOUS LES TESTS OK\n";
    return 0;
}
