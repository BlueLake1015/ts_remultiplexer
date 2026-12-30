/* tsremuxd: the remultiplexer as a service, administered in a web browser. */
#include "tsremux/tsremux.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <conio.h>
#include <io.h>
#define DEFAULT_DIR "C:\\ProgramData\\tsremux"
#define SERVICE_NAME "tsremuxd"
#else
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#define DEFAULT_DIR "/var/lib/tsremux"
#endif

static volatile sig_atomic_t quit;
static void on_signal(int s) { (void)s; quit = 1; }

static void usage(void)
{
    printf("tsremuxd %s - MPEG-2 transport stream remultiplexer\n\n"
           "  -d, --data DIR        configuration and state (default %s)\n"
           "  -b, --bind ADDRESS    address of the administration, instead of the configured one\n"
           "  -p, --port PORT       port of the administration, instead of the configured one\n"
           "  -q, --quiet           no messages on the console\n"
           "      --set-password U  asks for a new password of user U and ends\n"
#ifdef _WIN32
           "      --install         registers the Windows service with the options given, and starts it\n"
           "      --uninstall       stops and removes the Windows service\n"
#endif
           "      --version, --help\n", tsr_version(), DEFAULT_DIR);
}

static void nap(int ms)
{
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
#endif
}

static int set_password(const char *dir, const char *user)
{
    char pw[256] = "", err[256] = "";
    fprintf(stderr, "New password for %s: ", user);
#ifdef _WIN32
    int n = 0, c;
    if (_isatty(_fileno(stdin))) while ((c = _getch()) != '\r' && c != '\n' && c != 3) { if (c == 8) { if (n) n--; } else if (n < 255) pw[n++] = (char)c; }
    else if (fgets(pw, sizeof pw, stdin)) n = (int)strcspn(pw, "\r\n");
    pw[n] = 0;
#else
    struct termios t, u;
    int tty = isatty(0) && !tcgetattr(0, &t);
    if (tty) { u = t; u.c_lflag &= ~(tcflag_t)ECHO; tcsetattr(0, TCSANOW, &u); }
    if (!fgets(pw, sizeof pw, stdin)) pw[0] = 0;
    if (tty) tcsetattr(0, TCSANOW, &t);
    pw[strcspn(pw, "\r\n")] = 0;
#endif
    fprintf(stderr, "\n");
    if (!tsr_set_password(dir, user, pw, err, sizeof err)) { fprintf(stderr, "tsremuxd: %s\n", err); return 1; }
    fprintf(stderr, "The password is set. A running service has to be started again.\n");
    return 0;
}

static tsr_options opt = { DEFAULT_DIR, 1, 1, NULL, 0 };

#ifndef _WIN32
/* Tells systemd that the service is ready. */
static void notify(const char *text)
{
    const char *p = getenv("NOTIFY_SOCKET");
    if (!p || !*p) return;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    size_t n = strlen(p);
    if (n >= sizeof a.sun_path) return;
    memcpy(a.sun_path, p, n);
    if (a.sun_path[0] == '@') a.sun_path[0] = 0;
    int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return;
    if (sendto(s, text, strlen(text), MSG_NOSIGNAL, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n)) < 0) perror("sd_notify");
    close(s);
}
#else
#define notify(t) ((void)0)
#endif

static int run(void (*ready)(void))
{
    char err[512] = "";
    tsr_engine *e = tsr_open(&opt, err, sizeof err);
    if (!e) { fprintf(stderr, "tsremuxd: %s\n", err); return 1; }
    if (ready) ready();
    notify("READY=1");
    while (!quit) nap(100);
    notify("STOPPING=1");
    tsr_close(e);
    return 0;
}

#ifdef _WIN32
static SERVICE_STATUS_HANDLE svc;
static SERVICE_STATUS st = { SERVICE_WIN32_OWN_PROCESS, SERVICE_START_PENDING, 0, 0, 0, 0, 10000 };
static void report(DWORD state, DWORD code)
{
    st.dwCurrentState = state;
    st.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    st.dwWin32ExitCode = code;
    SetServiceStatus(svc, &st);
}
static void WINAPI on_control(DWORD c) { if (c == SERVICE_CONTROL_STOP || c == SERVICE_CONTROL_SHUTDOWN) { report(SERVICE_STOP_PENDING, 0); quit = 1; } }
static void svc_ready(void) { report(SERVICE_RUNNING, 0); }
static void WINAPI svc_main(DWORD n, LPSTR *v)
{
    (void)n; (void)v;
    svc = RegisterServiceCtrlHandlerA(SERVICE_NAME, on_control);
    report(SERVICE_START_PENDING, 0);
    int r = run(svc_ready);
    report(SERVICE_STOPPED, r ? ERROR_SERVICE_SPECIFIC_ERROR : 0);
}
static BOOL WINAPI on_console(DWORD c) { (void)c; quit = 1; Sleep(5000); return TRUE; }

static int install(void)
{
    char exe[MAX_PATH], cmd[2048];
    GetModuleFileNameA(NULL, exe, sizeof exe);
    int n = snprintf(cmd, sizeof cmd, "\"%s\" --service --data \"%s\"", exe, opt.data_dir);
    if (opt.web_bind) n += snprintf(cmd + n, sizeof cmd - n, " --bind %s", opt.web_bind);
    if (opt.web_port) snprintf(cmd + n, sizeof cmd - n, " --port %d", opt.web_port);
    SC_HANDLE m = OpenSCManagerA(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    SC_HANDLE s = m ? CreateServiceA(m, SERVICE_NAME, "TS Remultiplexer", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd, NULL, NULL, "Tcpip\0", NULL, NULL) : NULL;
    if (!s) { fprintf(stderr, "tsremuxd: the service cannot be installed, error %lu%s\n", GetLastError(), GetLastError() == ERROR_ACCESS_DENIED ? " (run as administrator)" : ""); return 1; }
    SERVICE_DESCRIPTIONA d = { "Remultiplexes MPEG-2 transport streams; administered in a web browser." };
    ChangeServiceConfig2A(s, SERVICE_CONFIG_DESCRIPTION, &d);
    SC_ACTION a[3] = { { SC_ACTION_RESTART, 2000 }, { SC_ACTION_RESTART, 5000 }, { SC_ACTION_RESTART, 30000 } };
    SERVICE_FAILURE_ACTIONSA f = { 86400, NULL, NULL, 3, a };
    ChangeServiceConfig2A(s, SERVICE_CONFIG_FAILURE_ACTIONS, &f);
    if (!StartServiceA(s, 0, NULL)) fprintf(stderr, "tsremuxd: installed, but it does not start: error %lu\n", GetLastError());
    else printf("The service %s is installed and running. Data: %s\n", SERVICE_NAME, opt.data_dir);
    CloseServiceHandle(s);
    CloseServiceHandle(m);
    return 0;
}
static int uninstall(void)
{
    SC_HANDLE m = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT), s = m ? OpenServiceA(m, SERVICE_NAME, SERVICE_ALL_ACCESS) : NULL;
    if (!s) { fprintf(stderr, "tsremuxd: no such service, or no rights; error %lu\n", GetLastError()); return 1; }
    SERVICE_STATUS q;
    ControlService(s, SERVICE_CONTROL_STOP, &q);
    for (int i = 0; i < 100 && QueryServiceStatus(s, &q) && q.dwCurrentState != SERVICE_STOPPED; i++) Sleep(100);
    BOOL ok = DeleteService(s);
    CloseServiceHandle(s);
    CloseServiceHandle(m);
    if (ok) printf("The service is removed. The data stay in place.\n");
    return ok ? 0 : 1;
}
#endif

int main(int argc, char **argv)
{
    const char *user = NULL;
    int mode = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(); return 0; }
        if (!strcmp(a, "--version")) { printf("%s\n", tsr_version()); return 0; }
        if (!strcmp(a, "--quiet") || !strcmp(a, "-q")) { opt.log_stderr = 0; continue; }
        if (!strcmp(a, "--install")) { mode = 1; continue; }
        if (!strcmp(a, "--uninstall")) { mode = 2; continue; }
        if (!strcmp(a, "--service")) { mode = 3; continue; }
        if (!v) { fprintf(stderr, "tsremuxd: unknown option or missing value: %s (see --help)\n", a); return 2; }
        i++;
        if (!strcmp(a, "--data") || !strcmp(a, "-d")) opt.data_dir = v;
        else if (!strcmp(a, "--bind") || !strcmp(a, "-b")) opt.web_bind = v;
        else if (!strcmp(a, "--port") || !strcmp(a, "-p")) {
            opt.web_port = atoi(v);
            if (opt.web_port < 1 || opt.web_port > 65535) { fprintf(stderr, "tsremuxd: bad port %s\n", v); return 2; }
        } else if (!strcmp(a, "--set-password")) user = v;
        else { fprintf(stderr, "tsremuxd: unknown option %s (see --help)\n", a); return 2; }
    }
    if (user) return set_password(opt.data_dir, user);
#ifdef _WIN32
    if (mode == 1) return install();
    if (mode == 2) return uninstall();
    if (mode == 3) {
        SERVICE_TABLE_ENTRYA t[] = { { SERVICE_NAME, svc_main }, { NULL, NULL } };
        return StartServiceCtrlDispatcherA(t) ? 0 : 1;
    }
    SetConsoleCtrlHandler(on_console, TRUE);
#else
    if (mode) { fprintf(stderr, "tsremuxd: that option is for Windows; on Linux use systemd (packaging/linux)\n"); return 2; }
#endif
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    return run(NULL);
}
