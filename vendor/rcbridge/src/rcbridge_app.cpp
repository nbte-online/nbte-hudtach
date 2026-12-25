// rcbridge_app.cpp - libRCBridge.so: "OBD Adapter" screen (car data -> RaceChrono) in iDrive (Vehicle Info) for NBT Evo.
//
// The screen only drives the rcbridge-qnx server that lives next to this library (ELM327 emulation over Wi-Fi,
// HSFZ to the car, see rcbridge.c). Start spawns `rcbridge-qnx serve` detached (own process group, keeps running
// when the screen is left), Stop runs `rcbridge-qnx stop`. While the screen is live a posted Runnable re-reads
// <state>/status.txt every second and checks the pid file, so a crashed server shows as "not running".
//
// ids shared with RCBridge.xml:
//   hmiState 200  main: buttons Start (raAction 31), Stop (32), Status (hmiAction 14 -> state 220), How to
//                 (hmiAction 12 -> state 210), server line (raDataModel 61), version label (raDataModel 67)
//   hmiState 220  status: Refresh (raAction 33), phone / car / values / counters lines (raDataModel 62..65);
//                 the pid line of status.txt is not shown
//   hmiState 210  how-to text (static labels)
// Log: /dev/shmem/rcbridge-app.log
#include "qnxmini.h"
#include "bmw_pluginapp.hpp"
#include "nbte_apps.hpp"

#define RCB_APP_VERSION "0.1.6"

namespace {

const unsigned kMainState = 200, kStatusState = 220;
const unsigned kActStart = 31, kActStop = 32, kActRefresh = 33;
const unsigned kLineModel0 = 61, kLineCount = 5, kVersionModel = 67;
const char* const kStateDir = "/var/opt/rcbridge";
const char* const kLogPath = "/dev/shmem/rcbridge-app.log";
const unsigned kPollMs = 1000;
const unsigned kMaxPolls = 900;                  // refresh for 15 minutes after the screen was last focused

bmw::PluginApp* g_app;
bmw::PluginApp* g_live;
void* g_vtbl[2 + bmw::kVtblSlots];
char g_server[256];
bool g_polling;
unsigned g_polls;

void alog(const char* fmt, ...) {
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    int fd = open(kLogPath, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) { write(fd, line, (size_t)n); close(fd); }
}

int readText(const char* path, char* buf, int cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = (int)read(fd, buf, (size_t)cap - 1);
    close(fd);
    if (n < 0) n = 0;
    buf[n] = 0;
    return n;
}

void statePath(char* dst, size_t n, const char* name) { snprintf(dst, n, "%s/%s", kStateDir, name); }

void showLines(bmw::PluginApp* app, const char* text) {
    const char* p = text;
    for (unsigned i = 0; i < kLineCount; i++) {
        char line[128];
        size_t j = 0;
        while (*p && *p != '\n' && j + 1 < sizeof line) line[j++] = *p++;
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
        line[j] = 0;
        app->updateModel(kLineModel0 + i, j ? line : " ");
    }
}

bool findServer() {
    static const char* const dirs[] = {"/var/opt/hmi/data/ID5/Plugins/RCBridge", "/opt/hmi/ID5/data/rw/Plugins/RCBridge",
                                       "/opt/hmi/ID5/data/ro/Plugins/RCBridge", "/fs/sda0/opt/hmi/ID5/data/rw/Plugins/RCBridge", 0};
    for (int i = 0; dirs[i]; i++) {
        snprintf(g_server, sizeof g_server, "%s/rcbridge-qnx", dirs[i]);
        if (access(g_server, F_OK) == 0) return true;
    }
    g_server[0] = 0;
    return false;
}

int serverPid() {                                // pid of a live server, 0 if none
    char path[128], buf[32];
    statePath(path, sizeof path, "rcbridge.pid");
    if (readText(path, buf, sizeof buf) <= 0) return 0;
    int pid = (int)strtol(buf, 0, 10);
    return pid > 0 && kill(pid, 0) == 0 ? pid : 0;
}

void showStatus(bmw::PluginApp* app) {
    char path[128], text[1024];
    if (!g_server[0] && !findServer()) { showLines(app, "rcbridge-qnx missing\nReinstall the RCBridge plugin"); return; }
    int pid = serverPid();
    statePath(path, sizeof path, "status.txt");
    int n = readText(path, text, sizeof text);
    if (!pid) {
        // keep the last car/phone lines for context, but say clearly that nothing is listening
        const char* rest = n > 0 ? strchr(text, '\n') : 0;
        char out[1024];
        snprintf(out, sizeof out, "Server: not running - press Start\n%s", rest ? rest + 1 : "");
        showLines(app, out);
        return;
    }
    showLines(app, n > 0 ? text : "Server: starting...");
}

// ---- polling (bmw::Runnable stand-in: vtable D1, D0, run) ------------------------------------------------------
struct PollRunnable { void** vptr; };
PollRunnable g_poll;
void* g_pollVtbl[5];
void runnableNoop(void*) {}

void pollRun(void*) {
    bmw::PluginApp* app = g_live;
    if (!app) { g_polling = false; return; }
    showStatus(app);
    if (++g_polls < kMaxPolls) app->post(reinterpret_cast<bmw::Runnable*>(&g_poll), kPollMs);
    else g_polling = false;
}

void startPolling(bmw::PluginApp* app) {
    g_polls = 0;
    if (g_polling) return;                       // one Runnable in flight at a time (it is a single static object)
    if (!g_pollVtbl[4]) {
        g_pollVtbl[2] = reinterpret_cast<void*>(&runnableNoop);
        g_pollVtbl[3] = reinterpret_cast<void*>(&runnableNoop);
        g_pollVtbl[4] = reinterpret_cast<void*>(&pollRun);
        g_poll.vptr = g_pollVtbl + 2;
    }
    g_polling = true;
    app->post(reinterpret_cast<bmw::Runnable*>(&g_poll), kPollMs);
}

// Start the server directly (no shell; system() fails inside HmiMain3D): stdio on /dev/null, own process group,
// default signal dispositions and an empty mask, so it outlives the screen and ignores HMI's signal setup.
int spawnServer(const char* cmd) {
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd < 0) { alog("open /dev/null failed, errno %d", qm_errno); return -1; }
    int fdmap[3] = {nullfd, nullfd, nullfd};
    struct qm_inheritance inh;
    memset(&inh, 0, sizeof inh);
    inh.flags = QM_SPAWN_SETGROUP | QM_SPAWN_SETSIGDEF | QM_SPAWN_SETSIGMASK;
    inh.pgroup = QM_SPAWN_NEWPGROUP;
    inh.sigdefault[0] = inh.sigdefault[1] = ~0ul;
    char arg0[] = "rcbridge-qnx";
    char arg1[16];
    snprintf(arg1, sizeof arg1, "%s", cmd);
    char* argv[] = {arg0, arg1, 0};
    char env0[] = "PATH=/proc/boot:/bin:/usr/bin:/sbin:/usr/sbin";
    char env1[] = "LD_LIBRARY_PATH=/proc/boot:/lib:/usr/lib";
    char* envp[] = {env0, env1, 0};
    int pid = spawn(g_server, 3, fdmap, &inh, argv, envp);
    int err = qm_errno;
    close(nullfd);
    alog("spawn(%s %s) -> %d", g_server, cmd, pid);
    if (pid <= 0) alog("spawn errno %d", err);
    return pid;
}

void reapLater(int pid) {                        // the stop command exits quickly; reap it so no zombie stays
    if (pid <= 0) return;
    for (int i = 0; i < 30; i++) {
        int status = 0;
        int r = waitpid(pid, &status, QM_WNOHANG);
        if (r == pid || r < 0) return;
        usleep(100000);
    }
}

// ---- handlers -----------------------------------------------------------------------------------------------
bool onStart(void*, const bmw::Parcel&) {
    if (!g_live) return true;
    if (!g_server[0] && !findServer()) { showLines(g_live, "rcbridge-qnx missing\nReinstall the RCBridge plugin"); return true; }
    if (serverPid()) { alog("start: already running"); showStatus(g_live); startPolling(g_live); return true; }
    mkdir(kStateDir, 0775);
    showLines(g_live, "Server: starting...");
    if (spawnServer("serve") <= 0) showLines(g_live, "Server could not start\nSee /dev/shmem/rcbridge-app.log");
    startPolling(g_live);
    return true;
}
bool onStop(void*, const bmw::Parcel&) {
    if (!g_live) return true;
    if (!serverPid()) { showStatus(g_live); return true; }
    reapLater(spawnServer("stop"));
    showStatus(g_live);
    startPolling(g_live);
    return true;
}
bool onRefresh(void*, const bmw::Parcel&) {
    if (g_live) { showStatus(g_live); startPolling(g_live); }
    return true;
}
bool onScreenFocus(void*, const bmw::Parcel&) {
    if (g_live) { showStatus(g_live); startPolling(g_live); }
    return true;
}

void addAction(bmw::PluginApp* self, unsigned id, bool (*stub)(void*, const bmw::Parcel&)) {
    bmw::ActionDelegate d;
    d.object = self;
    d.stub = stub;
    self->addHandler(id, d);
}

bool appOnInit(bmw::PluginApp* self) {
    g_live = self;
    g_polling = false;                           // a hot reload keeps the statics, not the posted poll
    addAction(self, kActStart, &onStart);
    addAction(self, kActStop, &onStop);
    addAction(self, kActRefresh, &onRefresh);
    bmw::ActionDelegate f;
    f.object = self;
    f.stub = &onScreenFocus;
    self->addHandler(kMainState, bmw::kHandlerFocus, f);
    self->addHandler(kStatusState, bmw::kHandlerFocus, f);
    bool ok = self->onInit();
    findServer();
    self->updateModel(kVersionModel, "RCBridge " RCB_APP_VERSION " - ELM327 port 35000");
    showLines(self, g_server[0] ? "Open to check the status" : "rcbridge-qnx missing");
    alog("onInit -> %d, server %s", (int)ok, g_server[0] ? g_server : "(missing)");
    return ok;
}

void appOnError(bmw::PluginApp*, unsigned code, const bmw::BasicString<char>& text) {
    const char* s = text.raw();
    alog("onError %u: %s", code, s ? s : "(null)");
}

void appOnFinalize(bmw::PluginApp* self) {
    alog("onFinalize");
    g_live = 0;
    self->onFinalize();
}

bmw::PluginApp* createApp(bmw::IDispatcher& dispatcher, const char* name, const bmw::Bundle& params,
                          const bmw::Bundle& config) {
    alog("create(%s) RCBridge " RCB_APP_VERSION, name ? name : "(null)");
    if (g_app) return 0;
    void* mem = ::operator new(bmw::kPluginAppStorage);
    memset(mem, 0, bmw::kPluginAppStorage);
    bmw::PluginApp* app = new (mem) bmw::PluginApp(dispatcher, bmw::BasicString<char>(name ? name : "RCBridge"), 1, 0,
                                                   bmw::RHMI_INTERFACE_VERSION_1, params, config);
    void** base = *reinterpret_cast<void***>(app);
    memcpy(g_vtbl, base - 2, sizeof g_vtbl);
    g_vtbl[2 + bmw::kSlotOnInit] = reinterpret_cast<void*>(&appOnInit);
    g_vtbl[2 + bmw::kSlotOnError] = reinterpret_cast<void*>(&appOnError);
    g_vtbl[2 + bmw::kSlotOnFinalize] = reinterpret_cast<void*>(&appOnFinalize);
    *reinterpret_cast<void***>(app) = g_vtbl + 2;
    g_app = app;
    return app;
}

void destroyApp(void* app) {
    alog("destroy(%p)", app);
    if (!app) return;
    g_live = 0;
    void** vt = *reinterpret_cast<void***>(app);
    reinterpret_cast<void (*)(void*)>(vt[1])(app);   // deleting destructor
    if (app == g_app) g_app = 0;
}

} // namespace

// Lets the Apps list show this screen (nbte_apps.hpp).
NBTE_OPEN_SCREEN(g_live, 60)

extern "C" __attribute__((visibility("default"))) PluginAppInfo pluginAppInfo = {
    1, 0, "OBD Adapter", "bmwssh", 1, &createApp, &destroyApp
};
