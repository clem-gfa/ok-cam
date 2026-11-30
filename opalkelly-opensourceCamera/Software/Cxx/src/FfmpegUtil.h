/**
 * Copyright (c) 2026 Opal Kelly Incorporated
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

// FfmpegUtil.h — locating and probing the external `ffmpeg` program, and the process pipes used to feed it (video recorder, FLAC
// audio recorder). Header-only, no dependency on the FrontPanel API.

#pragma once

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace okcli {
namespace video_detail {


// ---- child processes -----------------------------------------------------------------------------------------------------------
// ChildProcess starts a program WITHOUT a shell and, on Windows, WITHOUT a console window (CREATE_NO_WINDOW, below-normal priority: the
// encoders are background work). Before, popen() went through cmd.exe: every ffmpeg showed a terminal window, 8 at each FLAC segment.
//   * stdin  : a pipe written by write() (the raw PCM / video frames), closed by finish();
//   * stdout : discarded;  stderr : written to a log file (or discarded).
class ChildProcess {
public:
    ChildProcess() = default;
    ~ChildProcess() { abort(); }
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    bool start(const std::string& exe, const std::vector<std::string>& args, bool stdinPipe, const std::string& stderrPath, std::string& err) {
        abort();
#ifdef _WIN32
        return startWin(exe, args, stdinPipe, stderrPath, err);
#else
        return startPosix(exe, args, stdinPipe, stderrPath, err);
#endif
    }
    bool started() const { return m_started; }

    // Writes all of `n` bytes to the child's stdin; blocks while the child is slow. False if the child has gone.
    bool write(const void* data, std::size_t n) {
        const char* p = static_cast<const char*>(data);
        while (n > 0) {
#ifdef _WIN32
            DWORD w = 0;
            if (!WriteFile(m_in, p, DWORD(std::min<std::size_t>(n, 1u << 20)), &w, nullptr) || w == 0) return false;
#else
            const ssize_t w = ::write(m_in, p, std::min<std::size_t>(n, 1u << 20));
            if (w < 0) { if (errno == EINTR) continue; return false; }
#endif
            p += std::size_t(w);
            n -= std::size_t(w);
        }
        return true;
    }

    // Closes stdin, waits for the program to finish and returns its exit code (-1: unknown / not started).
    int finish() {
        if (!m_started) return -1;
        closeIn();
        int code = -1;
#ifdef _WIN32
        WaitForSingleObject(m_proc, INFINITE);
        DWORD c = 0;
        if (GetExitCodeProcess(m_proc, &c)) code = int(c);
        CloseHandle(m_proc);
        m_proc = nullptr;
#else
        int st = 0;
        while (waitpid(m_pid, &st, 0) < 0 && errno == EINTR) {}
        code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
        m_started = false;
        return code;
    }

    // Kills the program (if still running) and releases everything; used when the recording is abandoned.
    void abort() {
        if (!m_started) return;
        closeIn();
#ifdef _WIN32
        TerminateProcess(m_proc, 1);
        WaitForSingleObject(m_proc, 2000);
        CloseHandle(m_proc);
        m_proc = nullptr;
#else
        kill(m_pid, SIGKILL);
        int st = 0;
        while (waitpid(m_pid, &st, 0) < 0 && errno == EINTR) {}
#endif
        m_started = false;
    }

    // CPU time (user + system) the program has used so far, in seconds; -1 if unknown on this system.
    double cpuSeconds() const {
        if (!m_started) return -1;
#ifdef _WIN32
        FILETIME c, e, k, u;
        if (!GetProcessTimes(m_proc, &c, &e, &k, &u)) return -1;
        auto sec = [](const FILETIME& f) { return double((uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 1e-7; };
        return sec(k) + sec(u);
#elif defined(__linux__)
        std::FILE* f = std::fopen(("/proc/" + std::to_string(m_pid) + "/stat").c_str(), "r");
        if (!f) return -1;
        char buf[1024];
        const std::size_t n = std::fread(buf, 1, sizeof buf - 1, f);
        std::fclose(f);
        buf[n] = 0;
        const char* p = std::strrchr(buf, ')');                       // after the command name: state ppid ... utime stime
        if (!p) return -1;
        unsigned long ut = 0, st = 0;
        if (std::sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut, &st) != 2) return -1;
        return double(ut + st) / double(sysconf(_SC_CLK_TCK));
#else
        return -1;
#endif
    }

    // Runs a program to completion and returns what it printed (stdout + stderr). "" if it could not be started.
    static std::string run(const std::string& exe, const std::vector<std::string>& args) {
#ifdef _WIN32
        return runWin(exe, args);
#else
        return runPosix(exe, args);
#endif
    }

private:
#ifdef _WIN32
    static std::wstring widen(const std::string& s) {
        if (s.empty()) return std::wstring();
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
        std::wstring w(std::size_t(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), &w[0], n);
        return w;
    }
    static std::wstring quoteArg(const std::wstring& a) {              // CommandLineToArgvW rules
        if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
        std::wstring q = L"\"";
        for (std::size_t i = 0; i < a.size(); i++) {
            std::size_t backslashes = 0;
            while (i < a.size() && a[i] == L'\\') { i++; backslashes++; }
            if (i == a.size()) { q.append(backslashes * 2, L'\\'); break; }
            if (a[i] == L'"') { q.append(backslashes * 2 + 1, L'\\'); q.push_back(L'"'); }
            else { q.append(backslashes, L'\\'); q.push_back(a[i]); }
        }
        q.push_back(L'"');
        return q;
    }
    static std::wstring commandLine(const std::string& exe, const std::vector<std::string>& args) {
        std::wstring c = quoteArg(widen(exe));
        for (const auto& a : args) { c += L' '; c += quoteArg(widen(a)); }
        return c;
    }
    static HANDLE nulHandle(DWORD access, SECURITY_ATTRIBUTES* sa) {
        return CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    bool startWin(const std::string& exe, const std::vector<std::string>& args, bool stdinPipe, const std::string& stderrPath, std::string& err) {
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        HANDLE inR = nullptr, inW = nullptr;
        if (stdinPipe) {
            if (!CreatePipe(&inR, &inW, &sa, 1u << 20)) { err = "cannot create a pipe"; return false; }
            SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);          // the child must not inherit our end
        } else {
            inR = nulHandle(GENERIC_READ, &sa);
        }
        HANDLE outH = nulHandle(GENERIC_WRITE, &sa);
        HANDLE errH = stderrPath.empty() ? nulHandle(GENERIC_WRITE, &sa)
                                         : CreateFileW(widen(stderrPath).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdInput = inR; si.hStdOutput = outH; si.hStdError = errH;
        PROCESS_INFORMATION pi{};
        std::wstring cmd = commandLine(exe, args);
        const BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
        const DWORD lastErr = GetLastError();
        for (HANDLE h : {inR, outH, errH}) if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (!ok) {
            if (inW) CloseHandle(inW);
            err = "cannot start " + exe + " (error " + std::to_string(lastErr) + ")";
            return false;
        }
        CloseHandle(pi.hThread);
        m_proc = pi.hProcess;
        m_in = inW;
        m_started = true;
        return true;
    }
    static std::string runWin(const std::string& exe, const std::vector<std::string>& args) {
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        HANDLE r = nullptr, w = nullptr;
        if (!CreatePipe(&r, &w, &sa, 0)) return std::string();
        SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
        HANDLE in = nulHandle(GENERIC_READ, &sa);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdInput = in; si.hStdOutput = w; si.hStdError = w;
        PROCESS_INFORMATION pi{};
        std::wstring cmd = commandLine(exe, args);
        const BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        CloseHandle(w);
        if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
        std::string out;
        if (ok) {
            char buf[4096]; DWORD n = 0;
            while (ReadFile(r, buf, sizeof buf, &n, nullptr) && n > 0) out.append(buf, n);
            WaitForSingleObject(pi.hProcess, INFINITE);
            CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        }
        CloseHandle(r);
        return out;
    }
    void closeIn() { if (m_in) { CloseHandle(m_in); m_in = nullptr; } }
    HANDLE m_proc = nullptr, m_in = nullptr;
#else
    static void ignoreSigpipe() { static const bool once = [] { std::signal(SIGPIPE, SIG_IGN); return true; }(); (void)once; }
    static bool spawn(const std::string& exe, const std::vector<std::string>& args, int stdinFd, int stdoutFd, const std::string& stderrPath, pid_t& pid, int stderrFd, std::string& err) {
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        if (stdinFd >= 0) posix_spawn_file_actions_adddup2(&fa, stdinFd, 0); else posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
        if (stdoutFd >= 0) posix_spawn_file_actions_adddup2(&fa, stdoutFd, 1); else posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
        if (stderrFd >= 0) posix_spawn_file_actions_adddup2(&fa, stderrFd, 2);
        else if (!stderrPath.empty()) posix_spawn_file_actions_addopen(&fa, 2, stderrPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        else posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
        std::vector<std::string> store;
        store.push_back(exe);
        for (const auto& a : args) store.push_back(a);
        std::vector<char*> argv;
        for (auto& a : store) argv.push_back(&a[0]);
        argv.push_back(nullptr);
        const int rc = posix_spawnp(&pid, exe.c_str(), &fa, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&fa);
        if (rc != 0) { err = "cannot start " + exe + ": " + std::strerror(rc); return false; }
        return true;
    }
    bool startPosix(const std::string& exe, const std::vector<std::string>& args, bool stdinPipe, const std::string& stderrPath, std::string& err) {
        ignoreSigpipe();
        int in[2] = {-1, -1};
        if (stdinPipe) {
            if (::pipe(in) != 0) { err = "cannot create a pipe"; return false; }
            ::fcntl(in[0], F_SETFD, FD_CLOEXEC);            // neither end may leak into the next child (it would keep the pipe open)
            ::fcntl(in[1], F_SETFD, FD_CLOEXEC);
        }
        pid_t pid = 0;
        const bool ok = spawn(exe, args, in[0], -1, stderrPath, pid, -1, err);    // dup2 onto fd 0 clears close-on-exec for the child
        if (in[0] >= 0) ::close(in[0]);
        if (!ok) { if (in[1] >= 0) ::close(in[1]); return false; }
        m_pid = pid;
        m_in = in[1];
        m_started = true;
        return true;
    }
    static std::string runPosix(const std::string& exe, const std::vector<std::string>& args) {
        ignoreSigpipe();
        int p[2];
        if (::pipe(p) != 0) return std::string();
        ::fcntl(p[0], F_SETFD, FD_CLOEXEC);
        ::fcntl(p[1], F_SETFD, FD_CLOEXEC);
        pid_t pid = 0;
        std::string err;
        const bool ok = spawn(exe, args, -1, p[1], "", pid, p[1], err);
        ::close(p[1]);
        std::string out;
        if (ok) {
            char buf[4096]; ssize_t n;
            while ((n = ::read(p[0], buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR)) if (n > 0) out.append(buf, std::size_t(n));
            int st = 0;
            while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        }
        ::close(p[0]);
        return out;
    }
    void closeIn() { if (m_in >= 0) { ::close(m_in); m_in = -1; } }
    pid_t m_pid = 0;
    int m_in = -1;
#endif
    bool m_started = false;
};

// ffmpeg executable: "ffmpeg" (PATH) unless a usual Windows install location has one
inline std::string findFfmpeg() {
#ifdef _WIN32
    std::vector<std::string> cands;
    for (const char* v : {"LOCALAPPDATA", "ProgramFiles", "ProgramData", "USERPROFILE"})
        if (const char* e = std::getenv(v)) {
            const std::string b = e;
            if (std::string(v) == "LOCALAPPDATA") cands.push_back(b + "\\Microsoft\\WinGet\\Links\\ffmpeg.exe");
            if (std::string(v) == "ProgramFiles") cands.push_back(b + "\\ffmpeg\\bin\\ffmpeg.exe");
            if (std::string(v) == "ProgramData") cands.push_back(b + "\\chocolatey\\bin\\ffmpeg.exe");
            if (std::string(v) == "USERPROFILE") cands.push_back(b + "\\scoop\\shims\\ffmpeg.exe");
        }
    cands.push_back("C:\\ffmpeg\\bin\\ffmpeg.exe");
    for (const auto& c : cands) { std::error_code ec; if (std::filesystem::exists(c, ec)) return c; }
#endif
    return "ffmpeg";
}

// "h264" / "mjpeg" / "ffv1" encoders ffmpeg offers ("" if ffmpeg cannot be run)
inline std::string ffmpegEncoders(const std::string& ffmpeg) {
    return ChildProcess::run(ffmpeg, {"-hide_banner", "-encoders"});
}

inline bool hasEncoderList(const std::string& probeOutput) { return probeOutput.find("Encoders:") != std::string::npos; }

// Probing ffmpeg (starting it just to list its encoders) takes from 0.1 s to several seconds on Windows (cmd.exe start-up,
// antivirus scan of the first run): it is done on a background thread, once per ffmpeg path, and the result is cached. The
// application asks for it at start-up (prefetchFfmpegProbe), so that "Record" does not wait for it.
inline std::shared_future<std::string> encoderProbe(const std::string& ffmpeg, bool refresh = false) {
    static std::mutex mx;
    static std::map<std::string, std::shared_future<std::string>> cache;
    std::lock_guard<std::mutex> l(mx);
    auto it = cache.find(ffmpeg);
    if (it != cache.end() && !refresh) return it->second;
    auto prom = std::make_shared<std::promise<std::string>>();
    std::shared_future<std::string> fut = prom->get_future().share();
    cache[ffmpeg] = fut;
    std::thread([prom, ffmpeg] { prom->set_value(ffmpegEncoders(ffmpeg)); }).detach();
    return fut;
}

inline std::string ffmpegPathOrDefault(const std::string& given) {
    if (!given.empty()) return given;
    const char* env = std::getenv("OKCAM_FFMPEG");
    return (env && *env) ? env : findFfmpeg();
}

}  // namespace video_detail
}  // namespace okcli
