// hudtach_app.cpp - libHudTach.so: "HUD Tachometer" screen in iDrive (My Vehicle menu) for NBT Evo.
//
// The work is done by the hudtach-qnx daemon next to this library (hudtach.c): it reads engine rpm and road speed
// through the head unit's diagnostic link, draws an rpm bar and the gear in the head-up display, and writes the
// ready screen text to /dev/shmem/hudtach/screen.txt. The plugin starts the daemon when the HMI loads it (detached,
// own process group), so the tachometer works without this screen ever being opened; a posted Runnable re-reads the
// text 4x a second while the screen is in use, and otherwise only looks for a review request every 2 s.
//
// ids shared with HudTach.xml:
//   hmiState 300  status (71, 72), Tachometer (action 41, model 79), Show (action 120, model 134),
//                 How it works (hmiAction 13 -> 310), version label (raDataModel 78)
//   hmiState 310  explanation (static labels)
//   hmiState 320  Position on the HUD (hmiAction 14 from 300): note (raDataModel 127), six sliders 321..326 (gauge,
//                 raGaugeModel 121..126, 0..80 step 2, 40 = the default place; press 101,103..111, turn 102,104..112)
//                 for bar / gear / rpm x and y, Reset (113), Look (119). Every turn writes
//                 /var/opt/hudtach/layout.conf (outside the plugin folder: an update keeps it) and the state file
//                 "preview" (unix time + 60 s): the daemon draws a sample frame while it is in the future and reads the
//                 layout again within ~1 s, so the owner sees the HUD move while turning.
//   focusEvent 60 shows hmiState 300 (the dev hook: state file "open")
// Car data: ~2 s after onInit the plugin subscribes to the HMI's Car Data Service (engine.RPMSpeed,
// driving.speedActual, driving.gear, driving.shiftIndicator) and keeps /dev/shmem/hudtach/cds up to date for the
// daemon, which then needs no diagnostic requests at all.
// Log: /dev/shmem/hudtach-app.log
#include "qnxmini.h"
#include "bmw_pluginapp.hpp"
#include "nbte_apps.hpp"
#include "nbte_dev.hpp"
#include "nbte_drive_cds.hpp"
#include "ht_core.h"

#define HT_APP_VERSION "0.6.6"

namespace {

const unsigned kMainState = 300;
const unsigned kActShow = 120, kShowModel = 134;
const unsigned kActToggle = 41;
const unsigned kLineModel0 = 71, kLineCount = 2, kVersionModel = 78;
const unsigned kButtonModel = 79;
const unsigned kInfoState = 310, kPositionState = 320;
// Sliders 0..5 move (raGaugeModel 121..126, 0..80 step 2, 40 = the default place); 6, 7 size the gear and the
// rpm digits (131, 132: 0..30 step 1, size 50 + 5 * value percent, 10 = 100 %). Press action, turn = press + 1.
struct SliderIds { unsigned model, component, press; int step, max; };
const SliderIds kSliders[] = {
    {121, 321, 101, 2, 80}, {122, 322, 103, 2, 80}, {123, 323, 105, 2, 80},
    {124, 324, 107, 2, 80}, {125, 325, 109, 2, 80}, {126, 326, 111, 2, 80},
    {131, 331, 115, 1, 30}, {132, 332, 117, 1, 30}};
const unsigned kSliderCount = sizeof kSliders / sizeof kSliders[0], kMoveSliders = 6;
const unsigned kActReset = 113, kNoteModel = 127;
const unsigned kActLook = 119, kLookModel = 133;   // "Look: full" / "Look: bar only" (layout.conf strip=)
const int kSliderMid = 40;                        // raGaugeModel 0..80: 40 = no offset
const long kPreviewS = 60;                        // the sample frame stays this long after the last turn
const char* const kLayoutDir = "/var/opt/hudtach";
const char* const kLayoutPath = "/var/opt/hudtach/layout.conf";
const char* const kStateDir = "/dev/shmem/hudtach";
const char* const kLogPath = "/dev/shmem/hudtach-app.log";
const unsigned kOpenScreenEvent = 60;            // <focusEvent> whose target is kMainState
const unsigned kPollMs = 250;
const unsigned kIdlePollMs = 2000;               // screen not in use: only the review request is looked at
const unsigned kMaxPolls = 4 * 3600 * 4;         // keep refreshing for 4 hours after the screen was last focused

bmw::PluginApp* g_app;
bmw::PluginApp* g_live;
void* g_vtbl[2 + bmw::kVtblSlots];
char g_server[256];
char g_dir[200];                                // the plugin folder: daemon, hudsend, hudtach.conf
bool g_polling;
unsigned g_polls = kMaxPolls;                    // idle until the screen is focused
char g_shown[1024];
unsigned g_runs;                                 // pollRun calls: the CDS subscription goes out on the second one
bool g_cdsOn;

// ---- car data service -----------------------------------------------------------------------------------------
const char* const kCdsNames[] = {"engine.RPMSpeed", "driving.speedActual", "driving.gear", "driving.shiftIndicator"};
const int kCdsCount = 4;
int g_cds[kCdsCount] = {-1, -1, -1, -1};
unsigned g_cdsSeen[kCdsCount];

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
    if (n < 0) { buf[0] = 0; return -2; }
    buf[n] = 0;
    return n;
}

void statePath(char* dst, size_t n, const char* name) { snprintf(dst, n, "%s/%s", kStateDir, name); }

// push the lines to the models; skip when nothing changed (4 Hz polling, most reads are identical)
void showLines(bmw::PluginApp* app, const char* text) {
    if (!strcmp(text, g_shown)) return;
    snprintf(g_shown, sizeof g_shown, "%s", text);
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
    char label[64];                              // an older daemon writes no label: the XML text stays
    size_t j = 0;
    while (*p && *p != '\n' && j + 1 < sizeof label) label[j++] = *p++;
    label[j] = 0;
    if (j) app->updateModel(kButtonModel, label);
}

bool findServer() {
    static const char* const dirs[] = {"/var/opt/hmi/data/ID5/Plugins/HudTach", "/opt/hmi/ID5/data/rw/Plugins/HudTach",
                                       "/opt/hmi/ID5/data/ro/Plugins/HudTach",
                                       "/fs/sda0/opt/hmi/ID5/data/rw/Plugins/HudTach", 0};
    for (int i = 0; dirs[i]; i++) {
        snprintf(g_server, sizeof g_server, "%s/hudtach-qnx", dirs[i]);
        if (access(g_server, F_OK) == 0) {
            snprintf(g_dir, sizeof g_dir, "%s", dirs[i]);
            return true;
        }
    }
    g_server[0] = 0;
    return false;
}

int serverPid() {                                // pid of a live server, 0 if none
    char path[128], buf[32];
    statePath(path, sizeof path, "hudtach.pid");
    if (readText(path, buf, sizeof buf) <= 0) return 0;
    int pid = (int)strtol(buf, 0, 10);
    return pid > 0 && kill(pid, 0) == 0 ? pid : 0;
}

void showStatus(bmw::PluginApp* app) {
    char path[128], text[1024];
    if (!g_server[0] && !findServer()) {
        showLines(app, "hudtach-qnx missing\nReinstall the HUD Tachometer plugin");
        return;
    }
    statePath(path, sizeof path, "screen.txt");
    int n = readText(path, text, sizeof text);
    showLines(app, n > 0 && serverPid() ? text : "Starting...\n\n");
}

// The daemon reads the file whole. /dev/shmem has no rename, so the line keeps one length (padded with spaces)
// and goes out in one write at offset 0: a reader sees the old line or the new one, never an empty file.
void writeCds() {
    char line[40], path[128];
    snprintf(line, sizeof line, "%d %d %d %d", g_cds[0], g_cds[1], g_cds[2], g_cds[3]);
    size_t n = strlen(line);
    while (n < sizeof line - 1) line[n++] = ' ';
    line[sizeof line - 1] = '\n';
    statePath(path, sizeof path, "cds");
    int fd = open(path, O_WRONLY | O_CREAT, 0666);
    if (fd < 0) return;
    write(fd, line, sizeof line);
    close(fd);
}

// Runs on the HMI thread: parse, store, write the small file; nothing else.
void onCdsValue(int prop, const bmw::BasicString<unsigned short>& value) {
    char text[120];
    const unsigned short* w = value.raw();
    size_t n = 0;
    while (w && w[n] && n + 1 < sizeof text) { text[n] = w[n] < 0x80 ? (char)w[n] : '?'; n++; }
    text[n] = 0;
    const char* colon = strchr(text, ':');
    char* end = 0;
    long v = colon ? strtol(colon + 1, &end, 10) : -1;
    bool ok = colon && end != colon + 1 && v >= 0 && v < 100000 && !(prop == 0 && v > 12000) && !(prop == 1 && v > 500);
    if (++g_cdsSeen[prop] <= 3 || (ok ? g_cds[prop] < 0 : g_cds[prop] >= 0))
        alog("CDS %s = '%s' -> %s", kCdsNames[prop], text, ok ? "ok" : "not usable");
    int next = ok ? (int)v : -1;
    if (next == g_cds[prop]) return;
    g_cds[prop] = next;
    writeCds();
}
template <int P> bool onCds(void*, const bmw::BasicString<unsigned short>& value) { onCdsValue(P, value); return true; }
bool (* const kCdsStubs[kCdsCount])(void*, const bmw::BasicString<unsigned short>&) =
    {&onCds<0>, &onCds<1>, &onCds<2>, &onCds<3>};

void cdsSubscribe(bmw::PluginApp* app) {
    if (g_cdsOn) return;
    mkdir(kStateDir, 0777);
    for (int i = 0; i < kCdsCount; i++) {
        bmw::BasicString<char> name(kCdsNames[i]);
        bmw::CdsDelegate d;
        d.object = app;
        d.stub = kCdsStubs[i];
        app->cdsAddPropertyChangedEventHandler(name, 0, d);
    }
    nbte::drive::subscribe(app);                 // driving.mode -> /dev/shmem/nbte/drive, for show=sport
    g_cdsOn = true;
    alog("CDS: %d handlers registered (+ driving.mode)", kCdsCount);
}

void cdsUnsubscribe(bmw::PluginApp* app) {
    if (!g_cdsOn) return;
    for (int i = 0; i < kCdsCount; i++) {
        bmw::BasicString<char> name(kCdsNames[i]);
        app->cdsRemovePropertyChangedEventHandler(name);
    }
    nbte::drive::unsubscribe(app);
    g_cdsOn = false;
    char path[128];
    statePath(path, sizeof path, "cds");
    unlink(path);                                // the daemon falls back to the engine ECU
}

// ---- polling (bmw::Runnable stand-in: vtable D1, D0, run) ------------------------------------------------------
struct PollRunnable { void** vptr; };
PollRunnable g_poll;
void* g_pollVtbl[5];
void runnableNoop(void*) {}

/* Screen reviews in the emulator (nbte_dev.hpp): the state file "open" shows the app's screen. */
void openOnRequest(bmw::PluginApp* app) {
    char path[128];
    statePath(path, sizeof path, "open");
    if (!nbte::requested(path)) return;
    alog("open: focusEvent %u", kOpenScreenEvent);
    app->triggerEvent(kOpenScreenEvent);
}

void pollRun(void*) {
    bmw::PluginApp* app = g_live;
    if (!app) { g_polling = false; return; }
    openOnRequest(app);
    if (++g_runs == 2) cdsSubscribe(app);        // ~2 s after onInit, like other plugins do
    nbte::drive::refresh();
    static char s_loggedRaw[2][40];              // each new value once: which property the car uses, and its numbers
    nbte::drive::State& drive = nbte::drive::state();
    for (int i = 0; i < 2; i++) {
        if (!strcmp(drive.raw[i], s_loggedRaw[i])) continue;
        snprintf(s_loggedRaw[i], sizeof s_loggedRaw[i], "%s", drive.raw[i]);
        alog("%s = '%s' -> mode %d (%s)", i ? "driving.mode35up" : "driving.mode", drive.raw[i], drive.last.mode,
             nbte_drive_name(drive.last.mode));
    }
    bool inUse = g_polls < kMaxPolls;
    if (inUse) { showStatus(app); ++g_polls; }
    app->post(reinterpret_cast<bmw::Runnable*>(&g_poll), inUse ? kPollMs : kIdlePollMs);
}

void keepPolling(bmw::PluginApp* app) {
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

void startPolling(bmw::PluginApp* app) {         // the screen is in use: refresh it 4x a second from now on
    g_polls = 0;
    keepPolling(app);
}

// Start the daemon directly (no shell; system() fails inside HmiMain3D): stdio on /dev/null, own process group,
// default signal dispositions and an empty mask, so it outlives the screen and ignores HMI's signal setup.
int spawnServer() {
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd < 0) { alog("open /dev/null failed, errno %d", qm_errno); return -1; }
    int fdmap[3] = {nullfd, nullfd, nullfd};
    struct qm_inheritance inh;
    memset(&inh, 0, sizeof inh);
    inh.flags = QM_SPAWN_SETGROUP | QM_SPAWN_SETSIGDEF | QM_SPAWN_SETSIGMASK;
    inh.pgroup = QM_SPAWN_NEWPGROUP;
    inh.sigdefault[0] = inh.sigdefault[1] = ~0ul;
    char arg0[] = "hudtach-qnx";
    char arg1[] = "serve";
    char arg2[] = "--dir";
    char* argv[] = {arg0, arg1, arg2, g_dir, 0};
    char env0[] = "PATH=/proc/boot:/bin:/usr/bin:/sbin:/usr/sbin";
    char env1[] = "LD_LIBRARY_PATH=/proc/boot:/lib:/usr/lib";
    static char env2[80];
    char* envp[] = {env0, env1, 0, 0};
    const char* sock = getenv("SOCK");               // the emulator's network stack is not the default one
    if (sock && strlen(sock) < sizeof env2 - 6) {
        snprintf(env2, sizeof env2, "SOCK=%s", sock);
        envp[2] = env2;
    }
    int pid = spawn(g_server, 3, fdmap, &inh, argv, envp);
    int err = qm_errno;
    close(nullfd);
    alog("spawn(%s serve) -> %d", g_server, pid);
    if (pid <= 0) alog("spawn errno %d", err);
    return pid;
}

void ensureServer() {
    if (!g_server[0] && !findServer()) return;
    if (serverPid()) return;
    mkdir(kStateDir, 0777);
    spawnServer();
}

// ---- Position on the HUD ----------------------------------------------------------------------------------------
// Slider i: 0 bar x, 1 bar y, 2 gear x, 3 gear y, 4 rpm x, 5 rpm y. "up/down" sliders: right = up (y down).
int* layoutField(struct ht_layout* l, unsigned i) {
    int* f[kSliderCount] = {&l->bar_x, &l->bar_y, &l->gear_x, &l->gear_y, &l->rpm_x, &l->rpm_y,
                            &l->gear_size, &l->rpm_size};
    return f[i];
}
int sliderOf(unsigned i, int v) {
    if (i >= kMoveSliders) return (v - HT_SIZE_MIN) / 5;
    return kSliderMid + (i & 1 ? -v : v);
}
int offsetOf(unsigned i, int slider) {
    if (i >= kMoveSliders) return HT_SIZE_MIN + 5 * slider;
    return i & 1 ? kSliderMid - slider : slider - kSliderMid;
}

struct ht_layout g_layout;
unsigned g_sliderLogs;                           // the first values only: the log stays small

void readLayout() {
    char text[HT_LAYOUT_BYTES];
    if (readText(kLayoutPath, text, sizeof text) < 0) text[0] = 0;
    ht_layout_parse(&g_layout, text);
}

bool saveLayout(const char* setting = 0) {
    char old[HT_LAYOUT_BYTES], text[HT_LAYOUT_BYTES], tmp[96], fields[256];
    int count = readText(kLayoutPath, old, sizeof old);
    if (count == -1 && qm_errno == 2) old[0] = 0;  // ENOENT on first save
    else if (count < 0 || count == (int)sizeof old - 1) return false;
    if (!setting && ht_layout_format(&g_layout, fields, sizeof fields) < 0) return false;
    int n = ht_merge(old, setting ? setting : fields, text, sizeof text - 1);
    if (n < 0) return false;
    mkdir(kLayoutDir, 0775);
    snprintf(tmp, sizeof tmp, "%s.tmp", kLayoutPath);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    if (fd < 0) { alog("layout: cannot write %s, errno %d", tmp, qm_errno); return false; }
    bool ok = write(fd, text, (size_t)n) == n;
    close(fd);
    if (!ok || rename(tmp, kLayoutPath) != 0) {
        alog("layout: save failed, errno %d", qm_errno);
        unlink(tmp);
        return false;
    }
    return true;
}

void setPreview(long until) {                     // 0: off
    char path[128], text[32];
    statePath(path, sizeof path, "preview");
    if (!until) { unlink(path); return; }
    mkdir(kStateDir, 0777);
    int n = snprintf(text, sizeof text, "%ld\n", until);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) { write(fd, text, (size_t)n); close(fd); }
}

void setVisible(bmw::PluginApp* app, unsigned component, bool visible) {
    bmw::Parcel p(visible);
    app->setProperty(component, bmw::kPropVisible, p);
}

void showNote(bmw::PluginApp* app, bool saved) {
    char note[96];
    if (!saved) snprintf(note, sizeof note, "Could not save the position");
    else if (g_layout.bar_x || g_layout.bar_y || g_layout.gear_x || g_layout.gear_y || g_layout.rpm_x || g_layout.rpm_y)
        snprintf(note, sizeof note, "Bar %+d %+d  Gear %+d %+d  Rpm %+d %+d", g_layout.bar_x, -g_layout.bar_y,
                 g_layout.gear_x, -g_layout.gear_y, g_layout.rpm_x, -g_layout.rpm_y);
    else snprintf(note, sizeof note, "The HUD shows a sample frame");
    app->updateModel(kNoteModel, note);
}

void showLook(bmw::PluginApp* app) {
    app->updateModel(kLookModel, g_layout.strip ? "Look: bar only" : "Look: full (bar, gear, rpm)");
}

void showSliders(bmw::PluginApp* app) {
    showLook(app);
    // "Bar only" (strip=1) draws just the bar: only its two sliders stay, gear/rpm place and size are hidden.
    // "Full" shows all of them, whatever the display: the rpm digits may be drawn on the 6WA (mirrored onto the
    // HUD), and the display is known only after the daemon found it.
    for (unsigned i = 0; i < kSliderCount; i++) {
        app->updateModel(kSliders[i].model, sliderOf(i, *layoutField(&g_layout, i)));
        setVisible(app, kSliders[i].component, i < 2 || !g_layout.strip);
    }
}

// While the gauge turns, its changeAction value is the old value +-1 (40 -> 42 arrives as 41): only the press that
// ends the edit gives the gauge's real value. A turn is taken as whole steps from where the slider was, so the HUD
// preview and layout.conf follow the knob and never get the in-between values.
int turnedTo(int from, int reported, int step) {
    int d = reported - from;
    if (!d || step <= 1) return reported;
    int k = ((d < 0 ? -d : d) + step - 1) / step;
    return from + (d < 0 ? -k : k) * step;
}

void onSliderValue(unsigned i, const bmw::Parcel& args, bool press) {
    int reported = 0;
    if (!g_live || !args.readInt32(reported)) return;
    int value = press ? reported : turnedTo(sliderOf(i, *layoutField(&g_layout, i)), reported, kSliders[i].step);
    if (value < 0) value = 0;
    if (value > kSliders[i].max) value = kSliders[i].max;
    int offset = offsetOf(i, value);
    if (g_sliderLogs < 40) {
        g_sliderLogs++;
        alog("slider %u %s %d -> %d", i, press ? "press" : "turn", reported, value);
    }
    setPreview((long)time(0) + kPreviewS);
    if (*layoutField(&g_layout, i) == offset) return;
    *layoutField(&g_layout, i) = offset;
    bool saved = saveLayout();
    showNote(g_live, saved);
    ensureServer();
}
template <unsigned I, bool Press> bool onSlider(void*, const bmw::Parcel& args) {
    onSliderValue(I, args, Press);
    return true;
}

bool onReset(void*, const bmw::Parcel&) {
    if (!g_live) return true;
    ht_layout_defaults(&g_layout);
    bool saved = saveLayout();
    alog("layout: back to the default place");
    showSliders(g_live);
    showNote(g_live, saved);
    setPreview((long)time(0) + kPreviewS);
    return true;
}

// The bar alone (no gear, no rpm digits) or the whole frame; kept in layout.conf, so it survives updates.
bool onLook(void*, const bmw::Parcel&) {
    if (!g_live) return true;
    g_layout.strip = !g_layout.strip;
    bool saved = saveLayout();
    alog(g_layout.strip ? "look: bar only" : "look: full");
    showSliders(g_live);                        // the label and which sliders the new look has
    showNote(g_live, saved);
    setPreview((long)time(0) + kPreviewS);
    return true;
}

bool onPositionFocus(void*, const bmw::Parcel&) {
    if (!g_live) return true;
    ensureServer();
    readLayout();
    showSliders(g_live);
    showNote(g_live, true);
    setPreview((long)time(0) + kPreviewS);
    return true;
}

bool onInfoFocus(void*, const bmw::Parcel&) { setPreview(0); return true; }

// ---- handlers -----------------------------------------------------------------------------------------------
bool sportOnly() {
    char path[260], text[HT_LAYOUT_BYTES];
    snprintf(path, sizeof path, "%s/hudtach.conf", g_dir);
    int sport = readText(path, text, 2048) > 0 ? ht_option(text, "show", "sport", "always", 1) : 1;   // default: Sport only
    if (readText(kLayoutPath, text, sizeof text) <= 0) return sport;
    return ht_option(text, "show", "sport", "always", sport);
}

void showMode(bmw::PluginApp* app) {
    app->updateModel(kShowModel, sportOnly() ? "Show: Sport only" : "Show: always");
}

bool onShow(void*, const bmw::Parcel&) {
    if (!g_live) return true;
    if (saveLayout(sportOnly() ? "show=always\n" : "show=sport\n")) showMode(g_live);
    else g_live->updateModel(kShowModel, "Show: save failed");
    return true;
}

bool onToggle(void*, const bmw::Parcel&) {
    if (!g_live) return true;
    char text[HT_LAYOUT_BYTES];
    bool enabled = readText(kLayoutPath, text, sizeof text) <= 0 || ht_option(text, "enabled", "1", "0", 1);
    if (!saveLayout(enabled ? "enabled=0\n" : "enabled=1\n")) alog("tachometer: save failed");
    ensureServer();
    startPolling(g_live);
    return true;
}
bool onMainFocus(void*, const bmw::Parcel&) {
    setPreview(0);                               // back from Position on the HUD: the sample frame goes
    if (g_live) { ensureServer(); showMode(g_live); g_shown[0] = 0; showStatus(g_live); startPolling(g_live); }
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
    addAction(self, kActShow, &onShow);
    addAction(self, kActToggle, &onToggle);
    addAction(self, kActLook, &onLook);
    bmw::ActionDelegate f;
    f.object = self;
    f.stub = &onMainFocus;
    self->addHandler(kMainState, bmw::kHandlerFocus, f);
    f.stub = &onPositionFocus;
    self->addHandler(kPositionState, bmw::kHandlerFocus, f);
    f.stub = &onInfoFocus;
    self->addHandler(kInfoState, bmw::kHandlerFocus, f);
    static bool (* const presses[kSliderCount])(void*, const bmw::Parcel&) = {
        &onSlider<0, true>, &onSlider<1, true>, &onSlider<2, true>, &onSlider<3, true>, &onSlider<4, true>,
        &onSlider<5, true>, &onSlider<6, true>, &onSlider<7, true>};
    static bool (* const turns[kSliderCount])(void*, const bmw::Parcel&) = {
        &onSlider<0, false>, &onSlider<1, false>, &onSlider<2, false>, &onSlider<3, false>, &onSlider<4, false>,
        &onSlider<5, false>, &onSlider<6, false>, &onSlider<7, false>};
    for (unsigned i = 0; i < kSliderCount; i++) {
        addAction(self, kSliders[i].press, presses[i]);            // press: the real value
        addAction(self, kSliders[i].press + 1, turns[i]);          // turn: the old value +-1
    }
    addAction(self, kActReset, &onReset);
    bool ok = self->onInit();
    findServer();
    showMode(self);
    self->updateModel(kVersionModel, "HudTach " HT_APP_VERSION);
    showLines(self, g_server[0] ? "Starting...\n\n" : "hudtach-qnx missing\n\n");
    ensureServer();
    keepPolling(self);
    alog("onInit -> %d, server %s", (int)ok, g_server[0] ? g_server : "(missing)");
    return ok;
}

void appOnError(bmw::PluginApp*, unsigned code, const bmw::BasicString<char>& text) {
    const char* s = text.raw();
    alog("onError %u: %s", code, s ? s : "(null)");
}

void appOnFinalize(bmw::PluginApp* self) {
    alog("onFinalize");
    setPreview(0);
    cdsUnsubscribe(self);
    g_live = 0;
    self->onFinalize();
}

bmw::PluginApp* createApp(bmw::IDispatcher& dispatcher, const char* name, const bmw::Bundle& params,
                          const bmw::Bundle& config) {
    alog("create(%s) HudTach " HT_APP_VERSION, name ? name : "(null)");
    if (g_app) return 0;
    void* mem = ::operator new(bmw::kPluginAppStorage);
    memset(mem, 0, bmw::kPluginAppStorage);
    bmw::PluginApp* app = new (mem) bmw::PluginApp(dispatcher, bmw::BasicString<char>(name ? name : "HudTach"), 1, 0,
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
NBTE_OPEN_SCREEN(g_live, kOpenScreenEvent)

extern "C" __attribute__((visibility("default"))) PluginAppInfo pluginAppInfo = {
    1, 0, "HUD Tachometer", "bmwssh", 1, &createApp, &destroyApp
};
