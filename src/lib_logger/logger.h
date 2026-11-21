#ifndef LOGGER_H
#define LOGGER_H

#include <cstdio>
#include <cstdarg>
#include <mutex>

// Simple file logger using stdio. Works with both wxWidgets and standalone builds.
// Thread-safe: the GUI timer and the sensor polling threads both call LOGI,
// so every access to the shared FILE* is serialized by a mutex.
class Logger
{
public:
    // Opens the log file, discarding the previous run's contents: mode "w"
    // truncates the file in place, so after a restart only the current session
    // is logged and the file never disappears. Note that two simultaneously
    // running instances truncate each other - last startup wins.
    static void Init(const char* filename)
    {
        std::lock_guard<std::mutex> lock(s_mtx);
        if (s_file) fclose(s_file);
        s_file = fopen(filename, "w");
        if (!s_file)
            fprintf(stderr, "LoadGraph: cannot open %s for logging\n", filename);
    }

    static void Close()
    {
        std::lock_guard<std::mutex> lock(s_mtx);
        if (s_file)
        {
            fflush(s_file);
            fclose(s_file);
            s_file = nullptr;
        }
    }

    static bool IsOpen()
    {
        std::lock_guard<std::mutex> lock(s_mtx);
        return s_file != nullptr;
    }

    static void Info(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        write(fmt, args);
        va_end(args);
    }

    static void Error(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        write(fmt, args);
        va_end(args);
    }

private:
    static FILE* s_file;

    // Shared implementation of Info/Error: one lock acquisition per record, so
    // concurrent writers cannot interleave parts of the same line.
    static void write(const char* fmt, va_list args)
    {
        std::lock_guard<std::mutex> lock(s_mtx);
        if (!s_file) return;
        vfprintf(s_file, fmt, args);
        fputc('\n', s_file);
        fflush(s_file);
    }

    static std::mutex s_mtx;
};

#define LOGI(...) Logger::Info(__VA_ARGS__)
#define LOGE(...) Logger::Error(__VA_ARGS__)

#endif // LOGGER_H
