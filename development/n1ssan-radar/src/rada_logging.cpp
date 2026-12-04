// n1ssan-radar / src/rada_logging.cpp  - see rada_logging.h for the reasoning.

#include "rada_logging.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

namespace
{
    // ASCII paths only (%LOCALAPPDATA% plus an installed file name), widened by
    // hand because this project compiles with UNICODE defined.
    std::wstring Wide(const std::string& value)
    {
        std::wstring out;
        for (const char entry : value)
            out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(entry)));
        return out;
    }

    std::mutex g_mutex;
    std::string g_logPath;
    std::string g_statusFile;
    std::string g_lastRecord;

    // UTC breakdown from a time_t, computed arithmetically (days-from-civil / civil
    // from days). MSVC's _tz_uctooldst is not reliably declared through <ctime>
    // here, and a local-time fallback would be worse than useless: every staleness
    // check in the Bridge subtracts this stamp from its own clock, so an offset
    // error silently makes a dead feed look alive (or a live one look stale) by
    // whatever timezone the machine happens to be in.
    void UtcStamp(char* out, size_t size)
    {
        const long long days = static_cast<long long>(time(nullptr)) / 86400;
        const long long secondsOfDay = static_cast<long long>(time(nullptr)) % 86400;

        // Rather than re-derive the calendar here, walk it: a year/month loop over
        // at most ~56 iterations is clearer and provably correct for any date this
        // component can plausibly run on.
        long long year = 1970;
        long long monthStart = days; // day of year, counted from 1970-01-01

        auto daysInYear = [](long long y) -> int { return (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)) ? 366 : 365; };
        static const int daysInMonth[12] = { 31,28,31,30,31,30,31,31,30,31,30,31 };

        while (true)
        {
            const int length = daysInYear(year);
            if (monthStart < length) break;
            monthStart -= length;
            ++year;
        }

        long long month = 0;
        while (true)
        {
            int length = daysInMonth[month];
            if (month == 1 && ((year % 4 == 0 && (year % 100 != 0 || year % 400 == 0))) )
                length = 29;

            if (monthStart < length) break;
            monthStart -= length;
            ++month;
        }

        std::snprintf(out, size, "%04lld-%02d-%02dT%02d:%02d:%02dZ",
            year, static_cast<int>(month) + 1, static_cast<int>(monthStart) + 1,
            static_cast<int>(secondsOfDay / 3600),
            static_cast<int>((secondsOfDay / 60) % 60),
            static_cast<int>(secondsOfDay % 60));
    }

    void WriteFile(const char* text)
    {
        if (g_logPath.empty())
            return;

        FILE* file = nullptr;
        if (fopen_s(&file, g_logPath.c_str(), "a") != 0 || !file)
            return;

        fwrite(text, 1, std::strlen(text), file);
        fclose(file);
    }

    void AppendConsole(const char* line)
    {
        printf("%s", line);
    }
}

// The symbol the reused n1ssan sources link against. Declared by diagnostics/log
// .h, so a signature change there breaks this definition at compile time instead
// of becoming an argument-format bug at run time.
void Log(const char* fmt, ...)
{
    char formatted[1024]{};

    va_list args;
    va_start(args, fmt);
    std::vsnprintf(formatted, sizeof(formatted), fmt, args);
    va_end(args);

    AppendConsole(formatted);
    WriteFile(formatted);
}

namespace RadaLog
{
    void Initialize(const char* logPath, const char* statusDirectory)
    {
        std::lock_guard lock(g_mutex);

        g_logPath = logPath ? logPath : "";

        if (statusDirectory && *statusDirectory)
        {
            g_statusFile = std::string(statusDirectory) + "\\radar-"
                + std::to_string(GetCurrentProcessId()) + ".status";
        }
    }

    void NoteState(const char* state, const char* reason, const char* code)
    {
        char stamp[32]{};
        UtcStamp(stamp, sizeof(stamp));

        char line[512]{};
        if (code && *code)
        {
            std::snprintf(line, sizeof(line), "N1SSAN_STATUS|2|%s|%u|%s|%s|reason=%s|code=%s\n",
                stamp, GetCurrentProcessId(), "n1ssan-radar/0.1.0", state,
                (reason && *reason) ? reason : "-", code);
        }
        else
        {
            std::snprintf(line, sizeof(line), "N1SSAN_STATUS|2|%s|%u|%s|%s|reason=%s\n",
                stamp, GetCurrentProcessId(), "n1ssan-radar/0.1.0", state,
                (reason && *reason) ? reason : "-");
        }

        std::lock_guard lock(g_mutex);

        // Same write-once-changed discipline as the DLL's status record: a
        // 10 Hz loop must not turn into 10 file writes a second.
        if (g_lastRecord == line)
            return;

        g_lastRecord = line;

        if (g_statusFile.empty())
            return;

        const std::string temp = g_statusFile + ".tmp";
        FILE* file = nullptr;
        if (fopen_s(&file, temp.c_str(), "wb") != 0 || !file)
            return;

        fwrite(line, 1, std::strlen(line), file);
        fclose(file);

        // Atomic replace: the Bridge may read this file at any moment.
        MoveFileExW(Wide(temp).c_str(), Wide(g_statusFile).c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }

    void NoteFieldHealth(int checked, int resolved, const char* unresolvedNames)
    {
        char detail[256]{};
        std::snprintf(detail, sizeof(detail), "%d/%d fields resolved%s%s",
            resolved, checked,
            (unresolvedNames && *unresolvedNames) ? " missing=" : "",
            (unresolvedNames && *unresolvedNames) ? unresolvedNames : "");

        Log("[rada] field health: %s\n", detail);
    }

    void Flush() {}

    // Exposed for the snapshot document; forwards to this file's own breakdown.
    void UtcStamp(char* out, size_t size) { ::UtcStamp(out, size); }
}
