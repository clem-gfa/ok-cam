/**
 * Copyright (c) 2026 Opal Kelly Incorporated
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

// EncoderMonitor.h — what the background encoders are doing, for the "Encoders" window: one monitor per audio segment (8 FLAC
// files = 8 rows). Written by the writer thread (FlacFanoutSink), read by the GUI thread: everything is behind one mutex.

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace okcli {

struct EncoderRow {
    std::string name;            // e.g. "ch01-08"
    std::string path;            // output file
    std::string state;           // starting | running | finishing | done | error
    uint64_t bytesIn = 0;        // raw PCM handed to the encoder
    uint64_t bytesOut = 0;       // size of the file on disk now
    double blockedMs = 0;        // time the writer waited for this encoder (the pipe was full): high = this encoder is the bottleneck
    double cpuSeconds = -1;      // CPU time used by the encoder process so far (-1: unknown on this system)
    double startedAtMs = 0;      // wall time at the start of the segment (ms since the epoch of the steady clock)
    double elapsedMs = 0;        // since the first byte was written
};

class EncoderMonitor {
public:
    EncoderMonitor(std::string title, int segment) : m_title(std::move(title)), m_segment(segment) {}

    void setRows(const std::vector<std::string>& names, const std::vector<std::string>& paths) {
        std::lock_guard<std::mutex> l(m_mx);
        m_rows.assign(names.size(), EncoderRow());
        for (std::size_t i = 0; i < names.size(); i++) { m_rows[i].name = names[i]; m_rows[i].path = i < paths.size() ? paths[i] : ""; m_rows[i].state = "starting"; }
        m_t0 = Clock::now();
    }
    void setState(std::size_t i, const char* state) {
        std::lock_guard<std::mutex> l(m_mx);
        if (i < m_rows.size()) m_rows[i].state = state;
    }
    void setAllStates(const char* state) {
        std::lock_guard<std::mutex> l(m_mx);
        for (auto& r : m_rows) r.state = state;
    }
    void addInput(std::size_t i, uint64_t bytes, double blockedMs) {
        std::lock_guard<std::mutex> l(m_mx);
        if (i >= m_rows.size()) return;
        m_rows[i].bytesIn += bytes;
        m_rows[i].blockedMs += blockedMs;
        if (m_rows[i].state == "starting") m_rows[i].state = "running";
    }
    void setCpu(std::size_t i, double seconds) {
        std::lock_guard<std::mutex> l(m_mx);
        if (i < m_rows.size()) m_rows[i].cpuSeconds = seconds;
    }

    int segment() const { return m_segment; }
    const std::string& title() const { return m_title; }

    struct Snapshot {
        std::string title;
        int segment = 0;
        std::vector<EncoderRow> rows;
        bool finished = false;      // every row is done or in error
    };
    Snapshot snapshot() const {
        Snapshot s;
        {
            std::lock_guard<std::mutex> l(m_mx);
            s.title = m_title;
            s.segment = m_segment;
            s.rows = m_rows;
            const double now = std::chrono::duration<double, std::milli>(Clock::now() - m_t0).count();
            for (auto& r : s.rows) r.elapsedMs = now;
        }
        s.finished = !s.rows.empty();
        for (auto& r : s.rows) {
            std::error_code ec;
            if (!r.path.empty()) { const auto sz = std::filesystem::file_size(r.path, ec); if (!ec) r.bytesOut = uint64_t(sz); }
            if (r.state != "done" && r.state != "error") s.finished = false;
        }
        return s;
    }

private:
    using Clock = std::chrono::steady_clock;
    mutable std::mutex m_mx;
    std::string m_title;
    int m_segment;
    std::vector<EncoderRow> m_rows;
    Clock::time_point m_t0 = Clock::now();
};

}  // namespace okcli
