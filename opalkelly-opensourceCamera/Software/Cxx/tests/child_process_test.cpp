// Test de ChildProcess (FfmpegUtil.h) : lancement sans shell ni fenetre, tube stdin, fichier stderr, code de sortie, programme absent,
// pas de fuite de descripteurs entre enfants (sinon le premier enfant ne verrait jamais la fin de son stdin).
// Build : g++ -std=c++17 -I../src child_process_test.cpp -pthread -o child_process_test
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

#include "FfmpegUtil.h"

using namespace okcli::video_detail;
namespace fs = std::filesystem;

int main() {
#ifdef _WIN32
    std::cout << "test POSIX seulement (cat)\nTOUS LES TESTS OK\n";
    return 0;
#else
    const fs::path dir = fs::temp_directory_path() / ("okchild_" + std::to_string(std::rand()));
    fs::create_directories(dir);
    std::string err;
    // ---- a program that is not there
    {
        ChildProcess p;
        assert(!p.start("/nonexistent/program", {}, true, "", err) && !err.empty() && !p.started());
        assert(ChildProcess::run("/nonexistent/program", {}).empty());
    }
    // ---- stdin pipe -> file, exit code 0, stderr into a log file
    {
        ChildProcess p;
        assert(p.start("sh", {"-c", "cat > \"$0\"; echo to-stderr 1>&2", (dir / "out.bin").string()}, true, (dir / "err.log").string(), err));
        std::vector<char> data(3u << 20);
        for (std::size_t i = 0; i < data.size(); i++) data[i] = char(i * 7);
        assert(p.write(data.data(), data.size()));                    // 3 MB: more than a pipe holds, the child reads while we write
        assert(p.cpuSeconds() >= 0);
        assert(p.finish() == 0 && !p.started());
        assert(fs::file_size(dir / "out.bin") == data.size());
        std::ifstream f(dir / "out.bin", std::ios::binary); std::vector<char> back((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        assert(back == data);
        std::ifstream e(dir / "err.log"); std::string line; std::getline(e, line);
        assert(line == "to-stderr");
    }
    // ---- non-zero exit code
    {
        ChildProcess p;
        assert(p.start("sh", {"-c", "cat > /dev/null; exit 3"}, true, "", err));
        assert(p.finish() == 3);
    }
    // ---- two children at once: finishing the first must not depend on the second (no leaked pipe end)
    {
        ChildProcess a, b;
        assert(a.start("sh", {"-c", "cat > \"$0\"", (dir / "a.bin").string()}, true, "", err));
        assert(b.start("sh", {"-c", "cat > \"$0\"", (dir / "b.bin").string()}, true, "", err));
        const char x[] = "first";
        assert(a.write(x, 5));
        const auto t0 = std::chrono::steady_clock::now();
        assert(a.finish() == 0);                                       // would block for ever if b held a's pipe open
        assert(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 5.0);
        assert(b.write("second", 6) && b.finish() == 0);
        assert(fs::file_size(dir / "a.bin") == 5 && fs::file_size(dir / "b.bin") == 6);
    }
    // ---- a child that dies: write() reports it instead of killing us (SIGPIPE ignored)
    {
        ChildProcess p;
        assert(p.start("sh", {"-c", "exit 0"}, true, "", err));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::vector<char> big(1u << 20, 1);
        bool failed = false;
        for (int i = 0; i < 10 && !failed; i++) failed = !p.write(big.data(), big.size());
        assert(failed);
        p.finish();
    }
    // ---- abort kills a running child
    {
        ChildProcess p;
        assert(p.start("sh", {"-c", "sleep 30"}, true, "", err));
        const auto t0 = std::chrono::steady_clock::now();
        p.abort();
        assert(!p.started() && std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 5.0);
    }
    // ---- run(): stdout and stderr captured, arguments passed as they are (no shell: spaces, quotes, semicolons)
    {
        assert(ChildProcess::run("echo", {"a b", "c;d", "\"q\""}) == "a b c;d \"q\"\n");
        assert(ChildProcess::run("sh", {"-c", "echo out; echo err 1>&2"}) == "out\nerr\n");
    }
    fs::remove_all(dir);
    std::cout << "TOUS LES TESTS OK\n";
    return 0;
#endif
}
