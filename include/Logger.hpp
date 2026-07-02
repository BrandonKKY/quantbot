#pragma once
//
// Logger.hpp — Thread-safe singleton logger writing to console + file.
// Every line carries a millisecond timestamp. A single mutex guards both
// sinks so interleaved lines from worker threads can never tear.
//
// Note: levels are named Info/Warn/Error/Trade (not ALL_CAPS) on purpose —
// <windows.h>, pulled in transitively by httplib, #defines ERROR.
//

#include <atomic>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>

enum class LogLevel { Info, Warn, Error, Trade };

class Logger {
public:
    static Logger& instance() {
        static Logger logger; // C++11 magic static: thread-safe init
        return logger;
    }

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    void open(const std::string& filePath) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_file.open(filePath, std::ios::app);
        if (!m_file) {
            std::cerr << "[Logger] WARNING: cannot open log file: " << filePath
                      << " (console-only logging)\n";
        }
        m_fileOpen.store(m_file.is_open(), std::memory_order_release);
    }

    // Quiet mode (used by backtests): everything still reaches the log file,
    // but only Error lines hit the console so reports stay readable.
    void setConsoleQuiet(bool quiet) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_consoleQuiet.store(quiet, std::memory_order_release);
    }

    // Would a line at this level reach any sink right now? Lock-free; lets
    // hot call sites skip building the message ENTIRELY when it would be
    // dropped (string concatenation and fmtNum's ostringstream are heap
    // traffic even though log() discards the result — measured as part of
    // the sweep's allocator contention). Pattern:
    //   if (Logger::instance().enabled(LogLevel::Info)) logInfo(...);
    bool enabled(LogLevel level) const {
        return !m_consoleQuiet.load(std::memory_order_acquire) ||
               level == LogLevel::Error ||
               m_fileOpen.load(std::memory_order_acquire);
    }

    void log(LogLevel level, const std::string& message) {
        // Lock-free fast path: when no sink would consume the line (console
        // quiet, no file open), return WITHOUT touching the mutex. Measured
        // motivation: with an early-out placed under the lock, 25 sweep
        // threads still serialized on the mutex cache line itself (~9,000
        // acquisitions per job from the RiskManager's daily anchor alone),
        // which kept jobs scaling linearly. These two flags are read-mostly
        // atomics precisely so this check stays contention-free; the sinks
        // themselves remain mutex-guarded as before.
        const bool toConsole =
            !m_consoleQuiet.load(std::memory_order_acquire) || level == LogLevel::Error;
        const bool toFile = m_fileOpen.load(std::memory_order_acquire);
        if (!toConsole && !toFile) return;

        std::lock_guard<std::mutex> lock(m_mutex);
        const std::string line = timestamp() + " [" + levelName(level) + "] " + message;
        if (!m_consoleQuiet.load(std::memory_order_relaxed) || level == LogLevel::Error) {
            std::cout << line << std::endl;
        }
        if (m_file.is_open()) {
            m_file << line << '\n';
            m_file.flush(); // a crashed bot must not lose its last lines
        }
    }

private:
    Logger() = default;

    static const char* levelName(LogLevel level) {
        switch (level) {
            case LogLevel::Info:  return "INFO ";
            case LogLevel::Warn:  return "WARN ";
            case LogLevel::Error: return "ERROR";
            case LogLevel::Trade: return "TRADE";
        }
        return "?????";
    }

    static std::string timestamp() {
        using namespace std::chrono;
        const auto now = system_clock::now();
        const auto ms  = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
        const std::time_t t = system_clock::to_time_t(now);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        std::ostringstream os;
        os << std::put_time(&tm, "%Y-%m-%d %H:%M:%S")
           << '.' << std::setw(3) << std::setfill('0') << ms.count();
        return os.str();
    }

    std::mutex        m_mutex;
    std::ofstream     m_file;
    std::atomic<bool> m_consoleQuiet{false};
    std::atomic<bool> m_fileOpen{false};
};

// Convenience wrappers so call sites stay short.
inline void logInfo(const std::string& m)  { Logger::instance().log(LogLevel::Info,  m); }
inline void logWarn(const std::string& m)  { Logger::instance().log(LogLevel::Warn,  m); }
inline void logError(const std::string& m) { Logger::instance().log(LogLevel::Error, m); }
inline void logTrade(const std::string& m) { Logger::instance().log(LogLevel::Trade, m); }
