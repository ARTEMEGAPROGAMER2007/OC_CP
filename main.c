#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <wchar.h>

#define LIMIT 256
#define LINE 4096

typedef struct {
    char name[64];
    char command[LINE];
    char depends[LINE];
    int has_depends;
} Job;

static Job jobs[LIMIT];
static unsigned char edge[LIMIT][LIMIT];
static int count;

static int error(const char *text, const char *name)
{
    fprintf(stderr, "%s: %s\n", text, name);
    return 0;
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1]))
        s[--n] = 0;
    return s;
}

static int find_job(const char *name)
{
    for (int i = 0; i < count; i++)
        if (!strcmp(jobs[i].name, name))
            return i;
    return -1;
}

static int add_job(char *s)
{
    size_t len = strlen(s);
    if (len < 3 || s[len - 1] != ']')
        return error("Invalid section", s);
    s[len - 1] = 0;
    char *name = trim(s + 1);
    if (!*name || strlen(name) >= sizeof(jobs[0].name))
        return error("Invalid name", name);
    for (char *p = name; *p; p++)
        if (!isalnum((unsigned char)*p) && !strchr("_.-", *p))
            return error("Invalid name", name);
    if (find_job(name) >= 0)
        return error("Duplicate job", name);
    if (count == LIMIT)
        return error("Too many jobs", name);
    strcpy(jobs[count++].name, name);
    return 1;
}

static int read_config(FILE *file)
{
    char line[LINE];
    int number = 0;
    while (fgets(line, sizeof(line), file)) {
        number++;
        if (!strchr(line, '\n') && !feof(file)) {
            fprintf(stderr, "Line %d is too long\n", number);
            return 0;
        }
        char *s = line;
        if (number == 1 && !strncmp(s, "\xEF\xBB\xBF", 3))
            s += 3;
        s = trim(s);
        if (!*s || *s == ';' || *s == '#')
            continue;
        if (*s == '[') {
            if (!add_job(s))
                return 0;
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq || !count)
            return error("Invalid entry", s);
        *eq = 0;
        char *key = trim(s);
        char *value = trim(eq + 1);
        Job *job = &jobs[count - 1];
        if (!strcmp(key, "command")) {
            if (*job->command || !*value)
                return error("Empty or repeated command", job->name);
            strcpy(job->command, value);
        } else if (!strcmp(key, "depends")) {
            if (job->has_depends)
                return error("Repeated depends", job->name);
            job->has_depends = 1;
            strcpy(job->depends, value);
        } else {
            return error("Unknown field", key);
        }
    }
    if (ferror(file) || !count)
        return error("Cannot read jobs", "check the INI file");
    return 1;
}

static int build_graph(void)
{
    for (int i = 0; i < count; i++) {
        if (!*jobs[i].command)
            return error("Missing command", jobs[i].name);
        char *p = jobs[i].depends;
        if (!*p)
            continue;
        for (;;) {
            char *comma = strchr(p, ',');
            if (comma)
                *comma = 0;
            char *name = trim(p);
            int from = find_job(name);
            if (from < 0)
                return error("Unknown or empty dependency", name);
            if (edge[from][i])
                return error("Repeated dependency", name);
            edge[from][i] = 1;
            if (!comma)
                break;
            p = comma + 1;
        }
    }
    return 1;
}

static int connected(void)
{
    int queue[LIMIT] = {0}, seen[LIMIT] = {1};
    int tail = 1;
    for (int head = 0; head < tail; head++) {
        int u = queue[head];
        for (int v = 0; v < count; v++) {
            if (!seen[v] && (edge[u][v] || edge[v][u])) {
                seen[v] = 1;
                queue[tail++] = v;
            }
        }
    }
    return tail == count;
}

static int make_order(int order[])
{
    int incoming[LIMIT] = {0}, outgoing[LIMIT] = {0};
    for (int i = 0; i < count; i++)
        for (int j = 0; j < count; j++)
            if (edge[i][j]) {
                incoming[j]++;
                outgoing[i]++;
            }

    int tail = 0, ends = 0;
    for (int i = 0; i < count; i++) {
        if (!incoming[i])
            order[tail++] = i;
        if (!outgoing[i])
            ends++;
    }
    if (!tail || !ends)
        return error("Cycle", "no start or finish job");

    for (int head = 0; head < tail; head++) {
        int u = order[head];
        for (int v = 0; v < count; v++)
            if (edge[u][v] && --incoming[v] == 0)
                order[tail++] = v;
    }
    if (tail != count)
        return error("Cycle", "cannot order all jobs");
    return 1;
}

static int win_error(const char *where)
{
    DWORD code = GetLastError();
    fprintf(stderr, "%s failed (Windows error %lu)\n", where, code);
    return 0;
}

static int run_job(const Job *job, HANDLE group)
{
    wchar_t shell[MAX_PATH], command[LINE], args[LINE + 64];
    UINT len = GetSystemDirectoryW(shell, MAX_PATH);
    if (!len || len + 9 > MAX_PATH)
        return win_error("GetSystemDirectoryW");
    wcscpy_s(shell + len, MAX_PATH - len, L"\\cmd.exe");
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                             job->command, -1, command, LINE))
        return win_error("MultiByteToWideChar");
    if (swprintf(args, LINE + 64, L"cmd.exe /D /S /C \"%ls\"",
                 command) < 0)
        return error("Invalid command", job->name);

    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    si.cb = sizeof(si);
    printf("Running: %s\n", job->name);
    fflush(stdout);
    if (!CreateProcessW(shell, args, NULL, NULL, TRUE, CREATE_SUSPENDED,
                        NULL, NULL, &si, &pi))
        return win_error("CreateProcessW");
    if (!AssignProcessToJobObject(group, pi.hProcess) ||
        ResumeThread(pi.hThread) == (DWORD)-1) {
        win_error("AssignProcessToJobObject or ResumeThread");
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 0;
    }
    CloseHandle(pi.hThread);

    DWORD code;
    int success = 0;
    if (WaitForSingleObject(pi.hProcess, INFINITE) != WAIT_OBJECT_0)
        win_error("WaitForSingleObject");
    else if (!GetExitCodeProcess(pi.hProcess, &code))
        win_error("GetExitCodeProcess");
    else if (code != 0)
        fprintf(stderr, "Job %s failed: exit code %lu\n", job->name, code);
    else
        success = 1;

    CloseHandle(pi.hProcess);
    return success;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: Course_Project.exe file.ini\n");
        return 1;
    }
    FILE *file = fopen(argv[1], "r");
    if (!file) {
        perror(argv[1]);
        return 1;
    }
    int valid = read_config(file);
    if (fclose(file) != 0) {
        perror("fclose");
        return 1;
    }
    if (!valid || !build_graph())
        return 1;
    if (!connected()) {
        fprintf(stderr, "Graph is disconnected\n");
        return 1;
    }

    int order[LIMIT];
    if (!make_order(order))
        return 1;
    HANDLE group = CreateJobObjectW(NULL, NULL);
    if (!group) {
        win_error("CreateJobObjectW");
        return 1;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {0};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(group, JobObjectExtendedLimitInformation,
                                 &info, sizeof(info))) {
        win_error("SetInformationJobObject");
        CloseHandle(group);
        return 1;
    }

    for (int i = 0; i < count; i++) {
        if (!run_job(&jobs[order[i]], group)) {
            if (!TerminateJobObject(group, 1))
                win_error("TerminateJobObject");
            CloseHandle(group);
            return 1;
        }
    }
    CloseHandle(group);

    puts("All jobs completed");
    return 0;
}
