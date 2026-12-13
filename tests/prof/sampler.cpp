// SfMailbox test tool: a tiny sampling profiler for Windows (gprof does not
// sample worker threads there, and no other profiler is installed on the PC).
//
// Usage: sampler.exe <out.txt> <engine.exe> [engine args...] [<commands.txt]
// (a last argument starting with '<' feeds that file to the engine's stdin,
// e.g. "position ...", "go perft 5", "quit")
//
// Starts the engine (Below Normal priority) with the given arguments (e.g.
// "bench 16 1 13", or a command file fed through stdin), and about every
// millisecond suspends each of its threads, reads the instruction pointer and
// resumes it. Writes one line per sample: the RVA (address minus the image
// base) in hex. tests/prof/report.py maps the RVAs to function names with
// 'nm' and prints the profile.
//
// Build (MSYS2): g++ -O2 -static -o sampler.exe sampler.cpp

#include <windows.h>
#include <tlhelp32.h>

#include <cstdio>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: sampler out.txt engine.exe [args]\n");
        return 1;
    }
    std::string cmd = "\"" + std::string(argv[2]) + "\"";
    std::string input;
    for (int i = 3; i < argc; ++i)
        if (argv[i][0] == '<')
            input = argv[i] + 1;
        else
            cmd += " " + std::string(argv[i]);

    STARTUPINFOA        si{};
    PROCESS_INFORMATION pi{};
    si.cb = sizeof(si);
    if (!input.empty())
    {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        si.hStdInput  = CreateFileA(input.c_str(), GENERIC_READ, FILE_SHARE_READ, &sa,
                                    OPEN_EXISTING, 0, nullptr);
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError  = GetStdHandle(STD_ERROR_HANDLE);
        si.dwFlags |= STARTF_USESTDHANDLES;
    }
    std::vector<char> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (!CreateProcessA(nullptr, buf.data(), nullptr, nullptr, TRUE,
                        BELOW_NORMAL_PRIORITY_CLASS | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi))
    {
        std::fprintf(stderr, "CreateProcess failed\n");
        return 1;
    }

    // Image base of the main module: the PEB's ImageBaseAddress, read via the
    // initial thread's context (Rdx holds the PEB address at process start).
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_INTEGER;
    GetThreadContext(pi.hThread, &ctx);
    ULONG64 base = 0;
    SIZE_T  got  = 0;
    ReadProcessMemory(pi.hProcess, (LPCVOID) (ctx.Rdx + 0x10), &base, sizeof(base), &got);
    ResumeThread(pi.hThread);

    FILE* out = std::fopen(argv[1], "w");
    std::fprintf(out, "base %llx\n", (unsigned long long) base);
    long samples = 0;
    timeBeginPeriod(1);
    // The thread list is refreshed every 200 iterations (a system-wide thread
    // snapshot is slow); between refreshes the open handles are sampled.
    std::vector<HANDLE> threads;
    for (long it = 0; WaitForSingleObject(pi.hProcess, 1) == WAIT_TIMEOUT; ++it)
    {
        if (it % 200 == 0)
        {
            for (HANDLE h : threads)
                CloseHandle(h);
            threads.clear();
            HANDLE        snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                if (te.th32OwnerProcessID == pi.dwProcessId)
                    if (HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT
                                                 | THREAD_QUERY_INFORMATION,
                                               FALSE, te.th32ThreadID))
                        threads.push_back(th);
            CloseHandle(snap);
        }
        for (HANDLE th : threads)
        {
            if (SuspendThread(th) == (DWORD) -1)
                continue;
            CONTEXT c{};
            c.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(th, &c) && c.Rip >= base)
            {
                std::fprintf(out, "%llx\n", (unsigned long long) (c.Rip - base));
                ++samples;
            }
            ResumeThread(th);
        }
    }
    timeEndPeriod(1);
    std::fclose(out);
    std::fprintf(stderr, "sampler: %ld samples\n", samples);
    return 0;
}
