#pragma once

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

// Ties everything the program starts from now on to the program itself, so that
// one that is made to end takes its compilers and other tools with it. Windows
// then ends them by itself. Elsewhere they share a process group named after the
// program, and whoever ends it has to signal that group.
class c_process_tree
{
public:
    c_process_tree()
    {
#ifdef _WIN32
        m_job = CreateJobObjectW(nullptr, nullptr);
        limit(JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE);
        if (m_job) { AssignProcessToJobObject(m_job, GetCurrentProcess()); }
#else
        static_cast<void>(setpgid(0, 0));
#endif
    }

    // A program that ends by itself leaves the others alone.
    ~c_process_tree()
    {
#ifdef _WIN32
        limit(0);
        if (m_job) { CloseHandle(m_job); }
#endif
    }

    c_process_tree(const c_process_tree&) = delete;
    c_process_tree& operator=(const c_process_tree&) = delete;

private:
#ifdef _WIN32
    void limit(DWORD flags)
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = flags;
        if (m_job) { SetInformationJobObject(m_job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)); }
    }

    HANDLE m_job = nullptr;
#endif
};
