/* main.c - hudsend command line: bind libsys_dsi_base at run time and send the given HUDTerminal messages.
 *
 *   hudsend [-v] [-t SECONDS] [-n CLIENT_NAME] MESSAGE...
 *   MESSAGE = INST:FKT:HEX or INST:FKT:OP:HEX   (hex; OP defaults to 6 StartResultAck)
 *
 *   hudsend 2:220:0020 2:204:001701             HUD: show the nav area, then one arrow update
 *
 *   hudsend -s 2 < frames                      stream mode: one session, every input line is a batch
 *
 * Stream mode keeps one MOST session open: each line on standard input is a batch of messages (separated by
 * spaces), sent in order; a batch that arrives while another is going out replaces any batch still waiting
 * (the newest wins). An empty line or the end of input closes the session. Errors only on the output.
 *
 * Transmission type: 0 by default; a cluster that refuses a message with code 41 ("not available") gets it again
 * with type 4 and keeps getting 4 (some MINI clusters). -x 0 or -x 4 fixes the type, no switch.
 *
 * Exit status: 0 every message got a ResultAck, 1 some got an error answer, 2 setup failed, 3 timed out.
 */
#include "hudsend.h"

static const char *const g_library_paths[] = { "libsys_dsi_base.cpp-ne.so.4",
                                               "/opt/sys/lib/libsys_dsi_base.cpp-ne.so.4" };

static struct hs_message g_messages[HS_MAX_MESSAGES];

/* The broker's own dependencies live in /opt/sys/lib, which an SSH login shell does not put on the path. */
static void add_system_library_path(void)
{
    static const char system_lib[] = "/opt/sys/lib";
    const char *current = getenv("LD_LIBRARY_PATH");
    char path[1024];
    if (current && strstr(current, system_lib))
        return;
    snprintf(path, sizeof path, "%s%s%s", system_lib, current && *current ? ":" : "", current ? current : "");
    setenv("LD_LIBRARY_PATH", path, 1);
}

static void store_callback(void *app, unsigned offset, void *function)
{
    memcpy((char *)app + offset, &function, sizeof function);
}

static int bind_library(struct hs_dsi *dsi)
{
    static const char *const names[] = { "DSIInit", "DSIClientInit", "DSIClientRun", "DSIClientStop",
                                         "DSIClientFree", "DSIClientSendRegister", "DSIClientSetNotification",
                                         "DSIClientSendRequest", "DSICreateId", "DSIOpen", "DSIClose", "DSIWrite",
                                         "DSIRead", "DSIWriteString2", "DSIPostInternalEvent" };
    void *slots[sizeof names / sizeof names[0]];
    void *library = 0;
    unsigned i;
    add_system_library_path();
    for (i = 0; !library && i < sizeof g_library_paths / sizeof g_library_paths[0]; i++)
        library = dlopen(g_library_paths[i], QM_RTLD_NOW);
    if (!library) {
        printf("cannot open libsys_dsi_base: %s\n", dlerror());
        return -1;
    }
    for (i = 0; i < sizeof names / sizeof names[0]; i++)
        if (!(slots[i] = dlsym(library, names[i]))) {
            printf("libsys_dsi_base has no %s\n", names[i]);
            return -1;
        }
    /* Same order as the function pointers in struct hs_dsi. */
    memcpy(dsi, slots, sizeof slots);
    dsi->SetCallback = store_callback;
    return 0;
}

static void on_timeout(int signal_number)
{
    static const char text[] = "timed out waiting for the MOST server or the cluster\n";
    (void)signal_number;
    write(2, text, sizeof text - 1);
    _exit(HS_TIMEOUT);
}

/* Stream mode reader: one line of standard input per batch. */
static void *read_batches(void *unused)
{
    static char line[96 * 1024];
    size_t used = 0;
    (void)unused;
    for (;;) {
        char *end;
        ssize_t n = read(0, line + used, sizeof line - 1 - used);
        if (n <= 0)
            break;
        used += (size_t)n;
        line[used] = 0;
        while ((end = strchr(line, '\n')) != 0) {
            size_t taken = (size_t)(end - line) + 1;
            *end = 0;
            if (hs_stream_offer(line) != 0)
                printf("bad batch ignored\n");
            else if (!line[strspn(line, " \t\r")])
                return 0;
            memmove(line, line + taken, used - taken + 1);
            used -= taken;
        }
        if (used == sizeof line - 1) {
            printf("batch longer than %u bytes dropped\n", (unsigned)sizeof line);
            used = 0;
        }
    }
    hs_stream_offer("");
    return 0;
}

static int usage(void)
{
    printf("usage: hudsend [-v] [-q] [-t SECONDS] [-n CLIENT_NAME] [-x 0|4] [-f FBLOCK | -H FBLOCK@NODE] INST:FKT[:OP]:HEX...\n"
           "       hudsend [-v] [-t SECONDS] [-n CLIENT_NAME] [-x 0|4] -s INST[,INST]   (batches on standard input)\n"
           "  -q               do not wait for each reply before the next message\n"
           "  -x TYPE          DSI transmission type, fixed (default 0, 4 after a refusal with code 41)\n"
           "  -f FBLOCK        control this FBlock (hex) instead of HUDTerminal 82\n"
           "  -H FBLOCK@NODE   host this FBlock here and send its messages to MOST node NODE (hex)\n");
    return HS_SETUP_FAILED;
}

int main(int argc, char **argv)
{
    struct hs_dsi dsi;
    const char *client_name = "nbte-hudsend";
    long seconds = 20;
    int verbose = 0, count = 0, i, streams = 0;
    uint8_t stream_instances[4];
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) {
            verbose = 1;
        } else if (!strcmp(argv[i], "-q")) {
            hs_no_wait(1);
        } else if (!strcmp(argv[i], "-t") && i + 1 < argc) {
            seconds = strtol(argv[++i], 0, 10);
            if (seconds < 1 || seconds > 600)
                return usage();
        } else if (!strcmp(argv[i], "-n") && i + 1 < argc) {
            client_name = argv[++i];
            if (strlen(client_name) > 31)
                return usage();
        } else if (!strcmp(argv[i], "-x") && i + 1 < argc) {
            ++i;
            if (strcmp(argv[i], "0") && strcmp(argv[i], "4"))
                return usage();
            hs_transmission((uint32_t)(argv[i][0] - '0'), 1);
        } else if (!strcmp(argv[i], "-s") && i + 1 < argc) {
            char *at = argv[++i];
            while (*at && streams < 4) {
                long instance = strtol(at, &at, 16);
                if (instance < 0 || instance > 0xFF)
                    return usage();
                stream_instances[streams++] = (uint8_t)instance;
                if (*at == ',')
                    at++;
                else if (*at)
                    return usage();
            }
            if (!streams)
                return usage();
        } else if (!strcmp(argv[i], "-f") && i + 1 < argc) {
            long fblock = strtol(argv[++i], 0, 16);
            if (fblock < 1 || fblock > 0xFF)
                return usage();
            hs_control((uint8_t)fblock);
        } else if (!strcmp(argv[i], "-H") && i + 1 < argc) {
            char *node = 0;
            long fblock = strtol(argv[++i], &node, 16), target;
            if (fblock < 1 || fblock > 0xFF || *node != '@')
                return usage();
            target = strtol(node + 1, 0, 16);
            if (target < 1 || target > 0xFFFF)
                return usage();
            hs_host((uint8_t)fblock, (uint16_t)target);
        } else if (count == HS_MAX_MESSAGES || hs_parse_message(argv[i], &g_messages[count++]) != 0) {
            printf("bad message: %s\n", argv[i]);
            return usage();
        }
    }
    if (!count == !streams)
        return usage();
    if (bind_library(&dsi) != 0)
        return HS_SETUP_FAILED;
    signal(QM_SIGALRM, on_timeout);
    alarm((unsigned)seconds);
    if (streams) {
        qm_thread reader;
        hs_stream_prepare(&dsi);
        if (pthread_create(&reader, 0, read_batches, 0) != 0) {
            printf("cannot start the reader thread\n");
            return HS_SETUP_FAILED;
        }
        return hs_stream_run(&dsi, stream_instances, streams, client_name, verbose);
    }
    return hs_run(&dsi, g_messages, count, client_name, verbose);
}
