#include "crash.h"
#include "requests.h"

#include <fcntl.h>
#include <io.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <windows.h>

namespace {

/** How long the app may take to read the replies that are ready once it has closed the helper's stdin. */
constexpr std::chrono::seconds LAST_REPLIES_WAIT{1};

/**
 * Writes reply lines to stdout on a thread of its own. An app that does not read them can hold up only
 * that thread, never the one that reads requests and so learns that the app has gone. It lasts until the
 * process exits.
 */
class ReplyWriter {
public:
    ReplyWriter() { std::thread([this] { run(); }).detach(); }
    ReplyWriter(const ReplyWriter&) = delete;
    ReplyWriter& operator=(const ReplyWriter&) = delete;
    /** Write `line` after those already added; does nothing once `finish` was called. */
    void add(const std::string& line) {
        const std::lock_guard lock(mutex_);
        if (isFinishing_) return;
        lines_.push_back(line);
        changed_.notify_all();
    }
    /** Take no more lines, and wait up to `limit` for those added; whether all of them were written in full. */
    [[nodiscard]] bool finish(std::chrono::milliseconds limit) {
        std::unique_lock lock(mutex_);
        isFinishing_ = true;
        return changed_.wait_for(lock, limit, [this] { return lines_.empty(); });
    }
private:
    void run() {
        std::unique_lock lock(mutex_);
        while (true) {
            changed_.wait(lock, [this] { return !lines_.empty(); });
            // Kept until it is written, so that `finish` waits for it. Adding to a deque leaves it in place.
            const std::string& line = lines_.front();
            lock.unlock();
            std::fwrite(line.data(), 1, line.size(), stdout);
            std::fputc('\n', stdout);
            std::fflush(stdout);
            lock.lock();
            lines_.pop_front();
            changed_.notify_all();
        }
    }
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<std::string> lines_;
    bool isFinishing_{false};
};

}  // namespace

/**
 * `sentinel-desktop-helper.exe`: lets the desktop app reach the monitoring owner, start it, and manage
 * autostart (ADR 0008). Requests arrive on stdin and replies leave on stdout, one JSON object per line.
 */
int wmain() {
    sentinel::desktop::endSilentlyOnCrash();
    // Binary mode: a line ends in "\n" alone, and no byte of a message is translated.
    static_cast<void>(_setmode(_fileno(stdin), _O_BINARY));
    static_cast<void>(_setmode(_fileno(stdout), _O_BINARY));
    // Otherwise reading a request first flushes stdout, which waits while a reply is stuck.
    std::cin.tie(nullptr);
    try {
        static ReplyWriter writer;
        const auto write = [](const std::string& line) { writer.add(line); };
        std::string line;
        while (std::getline(std::cin, line)) sentinel::desktop::handleRequest(line, write);
        // The app has gone: abandon requests in flight, without waiting for the owner.
        if (writer.finish(LAST_REPLIES_WAIT)) std::_Exit(0);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "sentinel-desktop-helper: %s\n", error.what());
    }
    // Either no thread could be created, or a reply may be cut short, which exiting with 0 would hide.
    // Not through the C runtime, whose exit flushes stdout and so could wait for the stuck reply.
    TerminateProcess(GetCurrentProcess(), 1);
    return 1;
}
