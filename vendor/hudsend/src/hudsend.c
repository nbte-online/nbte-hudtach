/* hudsend.c - MOST HUDTerminal sender for the NBT Evo head unit (see hudsend.h for the protocol flow). */
#include "hudsend.h"

#define REQ_REGISTER_DEVICES     0x00   /* host an FBlock on this node */
#define REQ_REGISTER_DEV_CTRLS   0x01
#define REQ_PROCESS_MESSAGE      0x02
#define REQ_UNREGISTER_DEVICES   0x04
#define REQ_UNREGISTER_DEV_CTRLS 0x05
#define REQ_CLIENT_NAME          0x0F

#define EV_CLIENT     0x80000000u    /* u32 client id, u16 our MOST device address */
#define EV_MESSAGE    0x80000001u    /* one received MOST message */
#define EV_CONNECT    0x80000003u    /* u32 n, n x (u16 device address, u16 FBlock key) */
#define EV_DISCONNECT 0x80000004u    /* u32 n, n x u16 FBlock key */

#define TRANSMISSION_DEFAULT 0       /* the DSI message's transmission type: what every BMW cluster seen so far takes */
#define TRANSMISSION_ALT     4       /* the stock navigation's own; some MINI clusters take only this one */
#define VARIANT_TX_CONTROL   1       /* transmission variant holds an eTransmissionTXControl */
#define KIND_RECEIVED        2       /* received records carry a status word */

#define OP_ERROR_ACK  0x9
#define OP_RESULT_ACK 0xD
#define OP_ERROR      0xF
#define ERR_NOT_AVAILABLE 0x41       /* MOST error code: refused for the transmission type, see on_message */

#define MAX_KEYS 4

static const uint32_t g_event_ids[] = { 0x80000000u, 0x80000001u, 0x80000002u, 0x80000003u, 0x80000004u,
                                        0x80000005u, 0x80000006u, 0x80000007u, 0xC0000000u, 0xC0000001u,
                                        0xC0000002u, 0xC0000004u };
static const uint32_t g_notifications[] = { 0xC0000002u, 0xC0000004u, 0xC0000001u, 0xC0000000u };

struct key_state {
    uint16_t key;                 /* FBlock << 8 | instance */
    uint16_t device;              /* MOST address of the node that hosts it, once up */
    int up;
};

static struct {
    const struct hs_dsi *dsi;
    void *app;
    const struct hs_message *messages;
    int count;
    int next;                     /* index of the message to send next */
    int in_flight;                /* index of the message waiting for its reply, or -1 */
    int failed;
    int setup_failed;
    int finished;
    const char *client_name;
    int verbose;
    uint32_t client;
    uint16_t device;
    struct key_state keys[MAX_KEYS];
    int key_count;
    int batches;                  /* stream mode: batches sent in full */
} g_state;

/* ---- stream mode state ------------------------------------------------------------------------------------
 * Triple buffer between hs_stream_offer (reader thread) and the DSI loop: the writer fills g_batches[g_back],
 * then swaps it into g_middle with FRESH set; the loop swaps g_middle into g_front when FRESH is set. Neither
 * side waits for the other and the newest batch always wins. */
#define FRESH 4
#define STREAM_REPLY_SECONDS 5        /* a message unanswered this long ends the process (exit 3) */

struct batch {
    int count;
    struct hs_message messages[HS_MAX_MESSAGES];
};

static struct batch g_batches[3];
static int g_back = 1, g_middle = 0, g_front = 2;
static int g_streaming;               /* hs_stream_run is the caller */
static int g_no_wait;                 /* hs_no_wait: send the next message without waiting for the reply */
static int g_stop;                    /* atomic: end of input; honoured once no batch is waiting */
static int g_live;                    /* atomic: the loop's channel exists, wake-ups can be posted */

/* What hs_run addresses: HUDTerminal as a controller unless hs_host() chose an FBlock to host. */
static struct {
    uint8_t fblock;
    int host;
    uint16_t target;              /* host mode: node that receives the messages */
} g_role = { HS_HUD_TERMINAL, 0, 0 };

void hs_host(uint8_t fblock, uint16_t target)
{
    g_role.fblock = fblock;
    g_role.host = 1;
    g_role.target = target;
}

void hs_control(uint8_t fblock)
{
    g_role.fblock = fblock;
    g_role.host = 0;
    g_role.target = 0;
}

/* The transmission type of the control messages; switched once from 0 to 4 on a "not available" refusal unless
 * fixed. Kept for the whole process (stream mode: the whole session). */
static struct {
    uint32_t type;
    int fixed;
} g_tx = { TRANSMISSION_DEFAULT, 0 };

void hs_transmission(uint32_t type, int fixed)
{
    g_tx.type = type;
    g_tx.fixed = fixed;
}

void hs_no_wait(int on)
{
    g_no_wait = on;
}

uint32_t hs_transmission_in_use(void)
{
    return g_tx.type;
}

static uint32_t g_app_memory[(HS_APP_BYTES + 3) / 4] __attribute__((aligned(8)));

/* ---- output ---------------------------------------------------------------------------------------------- */

static void say(int fd, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void say(int fd, const char *format, ...)
{
    char line[512];
    va_list args;
    int n;
    va_start(args, format);
    n = vsnprintf(line, sizeof line - 1, format, args);
    va_end(args);
    if (n < 0)
        return;
    if (n > (int)sizeof line - 2)
        n = (int)sizeof line - 2;
    line[n++] = '\n';
    write(fd, line, (size_t)n);
}

#define info(...)  say(1, __VA_ARGS__)
#define warn(...)  say(2, __VA_ARGS__)
#define trace(...) do { if (g_state.verbose) say(2, __VA_ARGS__); } while (0)

static void hex_text(const uint8_t *data, unsigned length, char *out, unsigned out_size)
{
    static const char digits[] = "0123456789abcdef";
    unsigned i, at = 0;
    for (i = 0; i < length && at + 3 < out_size; i++) {
        if (i)
            out[at++] = ' ';
        out[at++] = digits[data[i] >> 4];
        out[at++] = digits[data[i] & 15];
    }
    out[at] = 0;
}

/* ---- argument parsing ------------------------------------------------------------------------------------ */

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse a hex number up to ':' or the end; advances *text past the ':'. */
static int hex_field(const char **text, unsigned max, unsigned *value)
{
    const char *p = *text;
    unsigned v = 0;
    int digits = 0, d;
    while ((d = hex_digit(*p)) >= 0) {
        v = v * 16 + (unsigned)d;
        if (v > max)
            return -1;
        p++;
        digits++;
    }
    if (!digits || (*p != ':' && *p != 0))
        return -1;
    *value = v;
    *text = *p == ':' ? p + 1 : p;
    return *p == ':' ? 1 : 0;      /* 1: more fields follow */
}

int hs_parse_message(const char *text, struct hs_message *out)
{
    const char *p = text, *colon;
    unsigned instance, function, operation = HS_OP_START_RESULT_ACK, n = 0;
    int hi, lo;
    if (hex_field(&p, 0xFF, &instance) != 1 || hex_field(&p, 0xFFF, &function) != 1)
        return -1;
    colon = strchr(p, ':');
    if (colon && hex_field(&p, 0xF, &operation) != 1)
        return -1;
    memset(out, 0, sizeof *out);
    while (*p) {
        if (n == HS_MAX_DATA || (hi = hex_digit(p[0])) < 0 || (lo = hex_digit(p[1])) < 0)
            return -1;
        out->data[n++] = (uint8_t)(hi << 4 | lo);
        p += 2;
    }
    out->instance = (uint8_t)instance;
    out->function = (uint16_t)function;
    out->operation = (uint8_t)operation;
    out->length = (uint16_t)n;
    return 0;
}

/* ---- streams --------------------------------------------------------------------------------------------- */

static int stream_failed(const void *stream)
{
    int error;
    memcpy(&error, (const char *)stream + HS_STREAM_ERROR, sizeof error);
    return error != 0;
}

static void put32(void *s, uint32_t v) { g_state.dsi->Write(s, &v, 4, 4); }
static void put16(void *s, uint16_t v) { g_state.dsi->Write(s, &v, 2, 2); }
static void put8(void *s, uint8_t v)   { g_state.dsi->Write(s, &v, 1, 1); }

static int get(void *s, void *v, int size)
{
    g_state.dsi->Read(s, v, size, size);
    return !stream_failed(s);
}

/* Send the open stream as request `id` and close it. */
static int send_request(void *stream, uint32_t id, uint32_t session)
{
    int ok = 0;
    if (stream_failed(stream))
        warn("request 0x%02x: stream write failed", (unsigned)id);
    else if (g_state.dsi->ClientSendRequest(g_state.app, id, session, stream) == -1)
        warn("request 0x%02x: DSIClientSendRequest failed", (unsigned)id);
    else
        ok = 1;
    g_state.dsi->Close(stream);
    return ok;
}

/* ---- requests -------------------------------------------------------------------------------------------- */

static void finish(void)
{
    uint32_t stream[HS_STREAM_BYTES / 4] __attribute__((aligned(8)));
    int i;
    if (g_state.finished)
        return;
    g_state.finished = 1;
    if (g_state.client) {
        g_state.dsi->Open(stream);
        put32(stream, g_state.client);
        put32(stream, (uint32_t)g_state.key_count);
        for (i = 0; i < g_state.key_count; i++)
            put16(stream, g_state.keys[i].key);
        send_request(stream, g_role.host ? REQ_UNREGISTER_DEVICES : REQ_UNREGISTER_DEV_CTRLS, g_state.dsi->CreateId());
    }
    __atomic_store_n(&g_live, 0, __ATOMIC_SEQ_CST);
    if (g_streaming)
        alarm(0);
    g_state.dsi->ClientStop(g_state.app, 0);
}

static void fail_setup(const char *why)
{
    warn("%s", why);
    g_state.setup_failed = 1;
    finish();
}

static void send_next(void);
static void take_batch(void);

static void register_keys(void)
{
    uint32_t stream[HS_STREAM_BYTES / 4] __attribute__((aligned(8)));
    int i;
    g_state.dsi->Open(stream);
    put32(stream, g_state.client);
    put32(stream, (uint32_t)g_state.key_count);
    for (i = 0; i < g_state.key_count; i++)
        put16(stream, g_state.keys[i].key);
    if (!send_request(stream, g_role.host ? REQ_REGISTER_DEVICES : REQ_REGISTER_DEV_CTRLS, g_state.dsi->CreateId())) {
        fail_setup("could not register the FBlock keys");
        return;
    }
    if (g_role.host) {
        /* A hosted FBlock is ours at once: no "connect" event follows. */
        for (i = 0; i < g_state.key_count; i++) {
            g_state.keys[i].up = 1;
            g_state.keys[i].device = g_role.target;
        }
        send_next();
    }
}

static const struct key_state *key_for(uint8_t instance)
{
    int i;
    for (i = 0; i < g_state.key_count; i++)
        if (g_state.keys[i].key == (g_role.fblock << 8 | instance))
            return &g_state.keys[i];
    return 0;
}

static void send_next(void)
{
    uint32_t stream[HS_STREAM_BYTES / 4] __attribute__((aligned(8)));
    const struct hs_message *m;
    const struct key_state *key;
    if (g_state.next == g_state.count) {
        if (!g_streaming) {
            finish();
            return;
        }
        /* Also reached once the keys are up: that ends the setup timeout, idle waiting has none. */
        if (g_state.count)
            g_state.batches++;
        g_state.count = g_state.next = 0;
        alarm(0);
        take_batch();
        return;
    }
    m = &g_state.messages[g_state.next];
    key = key_for(m->instance);
    if (!key) {
        warn("inst %u: not registered (stream mode: name it in -s)", m->instance);
        g_state.next++;
        g_state.failed++;
        send_next();
        return;
    }
    g_state.dsi->Open(stream);
    put32(stream, g_state.client);
    put32(stream, g_tx.type);
    put32(stream, VARIANT_TX_CONTROL);
    put32(stream, 0);                              /* eTransmissionTXControl: default */
    put16(stream, key->device);                    /* target node */
    put16(stream, g_state.device);                       /* source: our MOST address */
    put8(stream, g_role.fblock);
    put8(stream, m->instance);
    put16(stream, m->function);
    put8(stream, m->operation);
    put32(stream, g_state.client & 0xFFFFu);             /* sender handle */
    put32(stream, m->length);
    if (m->length)
        g_state.dsi->Write(stream, m->data, m->length, 1);
    g_state.in_flight = g_state.next++;
    trace("send inst %u fkt %03x op %x len %u -> 0x%04x", m->instance, m->function, m->operation, m->length,
          key->device);
    if (!send_request(stream, REQ_PROCESS_MESSAGE, g_state.dsi->CreateId())) {
        g_state.failed++;
    } else if (!g_role.host && !g_no_wait) {
        if (g_streaming)
            alarm(STREAM_REPLY_SECONDS);
        return;
    }
    /* Not sent, or a hosted FBlock's message: nothing answers it (the MOST server reports no transmission
       record either), so the next one goes out at once. */
    g_state.in_flight = -1;
    send_next();
}

/* ---- events ---------------------------------------------------------------------------------------------- */

static void on_client(void *stream)
{
    uint32_t client;
    uint16_t device;
    if (!get(stream, &client, 4) || !get(stream, &device, 2)) {
        fail_setup("client event unreadable");
        return;
    }
    g_state.client = client;
    g_state.device = device;
    trace("client 0x%08x, our device 0x%04x", (unsigned)client, device);
    register_keys();
}

static int all_keys_up(void)
{
    int i;
    for (i = 0; i < g_state.key_count; i++)
        if (!g_state.keys[i].up)
            return 0;
    return 1;
}

static void on_connect(void *stream)
{
    uint32_t n, i;
    uint16_t device, key;
    int k, was_ready = all_keys_up();
    if (!get(stream, &n, 4))
        return;
    for (i = 0; i < n && i < 64; i++) {
        if (!get(stream, &device, 2) || !get(stream, &key, 2))
            return;
        for (k = 0; k < g_state.key_count; k++)
            if (g_state.keys[k].key == key && !g_state.keys[k].up) {
                g_state.keys[k].up = 1;
                g_state.keys[k].device = device;
                trace("FBlock %02x.%02x up on device 0x%04x", key >> 8, key & 0xFF, device);
            }
    }
    if (!was_ready && all_keys_up() && g_state.in_flight < 0)
        send_next();
}

static void on_disconnect(void *stream)
{
    uint32_t n, i;
    uint16_t key;
    int k;
    if (!get(stream, &n, 4))
        return;
    for (i = 0; i < n && i < 64; i++) {
        if (!get(stream, &key, 2))
            return;
        for (k = 0; k < g_state.key_count; k++)
            if (g_state.keys[k].key == key && g_state.keys[k].up) {
                g_state.keys[k].up = 0;
                warn("FBlock %02x.%02x went away", key >> 8, key & 0xFF);
            }
    }
}

static void on_message(void *stream)
{
    static uint8_t data[0x1000];
    char hex[3 * 48 + 1];
    uint32_t transmission, kind, status = 0, handle, length;
    uint16_t target, source, function;
    uint8_t fblock, instance, operation;
    const struct hs_message *m;
    if (!get(stream, &transmission, 4) || !get(stream, &kind, 4) ||
        ((kind == 1 || kind == KIND_RECEIVED) && !get(stream, &status, 4)) ||
        !get(stream, &target, 2) || !get(stream, &source, 2) || !get(stream, &fblock, 1) ||
        !get(stream, &instance, 1) || !get(stream, &function, 2) || !get(stream, &operation, 1) ||
        !get(stream, &handle, 4) || !get(stream, &length, 4) || length > sizeof data)
        return;
    if (length) {
        g_state.dsi->Read(stream, data, (int)length, 1);
        if (stream_failed(stream))
            return;
    }
    hex_text(data, length < 48 ? length : 48, hex, sizeof hex);
    trace("event kind %u status 0x%x %04x->%04x %02x.%02x fkt %03x op %x %s", (unsigned)kind, (unsigned)status,
          source, target, fblock, instance, function, operation, hex);
    if (g_state.in_flight < 0 || fblock != g_role.fblock)
        return;
    m = &g_state.messages[g_state.in_flight];
    if (instance != m->instance || function != m->function)
        return;
    if (kind == KIND_RECEIVED && status)
        return;
    if (operation == OP_RESULT_ACK) {
        if (g_streaming)
            trace("inst %u fkt %03x: ResultAck %s", instance, function, hex);
        else
            info("inst %u fkt %03x: ResultAck %s", instance, function, hex);
    } else if (operation == OP_ERROR_ACK || operation == OP_ERROR) {
        /* ErrorAck carries [sender handle u16][code][info], Error [code][info]. Code 0x41 to a message sent with
         * type 0: some clusters (MINI F5x) refuse every control message with type 0 and take type 4, so the
         * same message goes again with 4, and so does everything after it. Never back from 4. */
        uint8_t code = operation == OP_ERROR_ACK ? (length >= 3 ? data[2] : 0) : (length ? data[0] : 0);
        if (code == ERR_NOT_AVAILABLE && !g_tx.fixed && g_tx.type == TRANSMISSION_DEFAULT && !g_role.host) {
            info("inst %u fkt %03x: refused with code 41 on transmission type %u: type %u from now on", instance,
                 function, (unsigned)g_tx.type, (unsigned)TRANSMISSION_ALT);
            g_tx.type = TRANSMISSION_ALT;
            g_state.next = g_state.in_flight;
            g_state.in_flight = -1;
            send_next();
            return;
        }
        info("inst %u fkt %03x: %s %s", instance, function, operation == OP_ERROR ? "Error" : "ErrorAck", hex);
        g_state.failed++;
    } else {
        trace("inst %u fkt %03x: op %x %s (waiting)", instance, function, operation, hex);
        return;
    }
    g_state.in_flight = -1;
    send_next();
}

/* ---- DSI callbacks --------------------------------------------------------------------------------------- */

static void on_connected(void *app)
{
    uint32_t stream[HS_STREAM_BYTES / 4] __attribute__((aligned(8)));
    uint32_t session = g_state.dsi->CreateId();
    unsigned i;
    (void)app;
    trace("connected to DSYSMOSTServer");
    if (g_state.dsi->ClientSendRegister(g_state.app, g_event_ids, (int)(sizeof g_event_ids / sizeof g_event_ids[0]),
                                  session) < 0) {
        fail_setup("DSIClientSendRegister failed");
        return;
    }
    g_state.dsi->Open(stream);
    g_state.dsi->WriteString2(stream, &g_state.client_name);
    if (!send_request(stream, REQ_CLIENT_NAME, session)) {
        fail_setup("could not register the MOST client");
        return;
    }
    for (i = 0; i < sizeof g_notifications / sizeof g_notifications[0]; i++)
        if (g_state.dsi->ClientSetNotification(g_state.app, g_notifications[i]) < 0)
            warn("DSIClientSetNotification(0x%08x) failed", (unsigned)g_notifications[i]);
    /* DSIClientRun made the receive channel before calling us: from now on hs_stream_offer can wake the loop. */
    if (g_streaming)
        __atomic_store_n(&g_live, 1, __ATOMIC_SEQ_CST);
}

static void on_disconnected(void *app)
{
    (void)app;
    if (!g_state.finished)
        fail_setup("DSYSMOSTServer disconnected");
}

static void on_response(void *app, void *stream, const void *event)
{
    uint32_t type, id;
    (void)app;
    memcpy(&type, (const char *)event + HS_EVENT_TYPE, 4);
    memcpy(&id, (const char *)event + HS_EVENT_ID, 4);
    if (type == 0x201 || type == 0x204 || type == 0x205) {
        warn("%s 0x%08x", type == 0x201 ? "invalid response" : "request rejected", (unsigned)id);
        if (!g_state.client)
            fail_setup("the MOST server refused this client");
        return;
    }
    switch (id) {
    case EV_CLIENT:     on_client(stream); break;
    case EV_MESSAGE:    on_message(stream); break;
    case EV_CONNECT:    on_connect(stream); break;
    case EV_DISCONNECT: on_disconnect(stream); break;
    default:            break;
    }
}

static void on_exit_loop(void *app) { (void)app; }

/* ---- stream mode ----------------------------------------------------------------------------------------- */

/* On the DSI thread: start the newest offered batch, if there is one and nothing is being sent. */
static void take_batch(void)
{
    struct batch *b;
    if (g_state.finished || g_state.in_flight >= 0 || g_state.next < g_state.count || !g_state.key_count
        || !all_keys_up())
        return;
    if (!(__atomic_load_n(&g_middle, __ATOMIC_ACQUIRE) & FRESH)) {
        if (__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE))
            finish();
        return;
    }
    g_front = __atomic_exchange_n(&g_middle, g_front, __ATOMIC_ACQ_REL) & 3;
    b = &g_batches[g_front];
    g_state.messages = b->messages;
    g_state.count = b->count;
    g_state.next = 0;
    trace("batch of %d", g_state.count);
    send_next();
}

static void on_internal(void *app, int a, int b)
{
    (void)app; (void)a; (void)b;
    take_batch();
}

int hs_stream_offer(const char *line)
{
    struct batch *b = &g_batches[g_back];
    char token[2 * HS_MAX_DATA + 32];
    const char *p = line;
    int count = 0;
    while (*p) {
        size_t n;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            p++;
        if (!*p)
            break;
        n = strcspn(p, " \t\r\n");
        if (n >= sizeof token || count == HS_MAX_MESSAGES)
            return -1;
        memcpy(token, p, n);
        token[n] = 0;
        if (hs_parse_message(token, &b->messages[count]) != 0)
            return -1;
        count++;
        p += n;
    }
    if (count) {
        b->count = count;
        g_back = __atomic_exchange_n(&g_middle, g_back | FRESH, __ATOMIC_ACQ_REL) & 3;
    } else {
        __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&g_live, __ATOMIC_SEQ_CST)) {
        int channel;
        memcpy(&channel, (const char *)g_state.app + HS_APP_CHANNEL, sizeof channel);
        if (g_state.dsi->PostInternalEvent(channel, 0, 1, 0, 0) == -1)
            warn("could not wake the MOST loop");
    }
    return 0;
}

/* ---- run ------------------------------------------------------------------------------------------------- */

static int collect_keys(const struct hs_message *messages, int count)
{
    int i;
    for (i = 0; i < count; i++) {
        uint16_t key = (uint16_t)(g_role.fblock << 8 | messages[i].instance);
        int k, known = 0;
        for (k = 0; k < g_state.key_count; k++)
            known |= g_state.keys[k].key == key;
        if (known)
            continue;
        if (g_state.key_count == MAX_KEYS)
            return -1;
        g_state.keys[g_state.key_count++].key = key;
    }
    return 0;
}

static void reset(const struct hs_dsi *dsi, const char *client_name, int verbose)
{
    memset(&g_state, 0, sizeof g_state);
    memset(g_app_memory, 0, sizeof g_app_memory);
    g_state.dsi = dsi;
    g_state.app = g_app_memory;
    g_state.in_flight = -1;
    g_state.client_name = client_name;
    g_state.verbose = verbose;
}

static int run_client(const struct hs_dsi *dsi)
{
    int rc;
    dsi->Init();
    rc = dsi->ClientInit(g_state.app, "DSYSMOSTServer", "MOSTSubSystem", 4, 5);
    if (rc != 0) {
        warn("DSIClientInit failed: %d", rc);
        return HS_SETUP_FAILED;
    }
    dsi->SetCallback(g_state.app, HS_APP_ON_CONNECTED, (void *)on_connected);
    dsi->SetCallback(g_state.app, HS_APP_ON_DISCONNECTED, (void *)on_disconnected);
    dsi->SetCallback(g_state.app, HS_APP_ON_RESPONSE, (void *)on_response);
    dsi->SetCallback(g_state.app, HS_APP_ON_EXIT_LOOP, (void *)on_exit_loop);
    if (g_streaming)
        dsi->SetCallback(g_state.app, HS_APP_ON_INTERNAL, (void *)on_internal);
    dsi->ClientRun(g_state.app);
    dsi->ClientFree(g_state.app);
    return 0;
}

int hs_run(const struct hs_dsi *dsi, const struct hs_message *messages, int count, const char *client_name,
           int verbose)
{
    g_streaming = 0;
    reset(dsi, client_name, verbose);
    g_state.messages = messages;
    g_state.count = count;
    if (count <= 0 || count > HS_MAX_MESSAGES || collect_keys(messages, count) != 0)
        return HS_SETUP_FAILED;
    if (run_client(dsi) != 0)
        return HS_SETUP_FAILED;

    if (g_state.setup_failed || g_state.next < g_state.count || g_state.in_flight >= 0)
        return HS_SETUP_FAILED;
    if (g_role.host)
        info("%d/%d handed to the MOST server", g_state.count - g_state.failed, g_state.count);
    else
        info("%d/%d answered with ResultAck", g_state.count - g_state.failed, g_state.count);
    return g_state.failed ? HS_SOME_FAILED : HS_OK;
}

int hs_stream_run(const struct hs_dsi *dsi, const uint8_t *instances, int count, const char *client_name,
                  int verbose)
{
    static struct hs_message keys_only[MAX_KEYS];
    int i;
    if (count <= 0 || count > MAX_KEYS)
        return HS_SETUP_FAILED;
    g_streaming = 1;
    /* Not reset(): hs_stream_offer may already have run on the reader thread and must find g_state.dsi and
     * g_state.app. */
    g_state.messages = 0;
    g_state.count = g_state.next = 0;
    g_state.in_flight = -1;
    g_state.failed = g_state.setup_failed = g_state.finished = g_state.batches = 0;
    g_state.client = 0;
    g_state.key_count = 0;
    g_state.client_name = client_name;
    g_state.verbose = verbose;
    for (i = 0; i < count; i++)
        keys_only[i].instance = instances[i];
    if (collect_keys(keys_only, count) != 0 || run_client(dsi) != 0)
        return HS_SETUP_FAILED;
    if (g_state.setup_failed)
        return HS_SETUP_FAILED;
    info("stream: %d batches sent, %d messages failed", g_state.batches, g_state.failed);
    return g_state.failed ? HS_SOME_FAILED : HS_OK;
}

void hs_stream_prepare(const struct hs_dsi *dsi)
{
    reset(dsi, "", 0);
    g_middle &= 3;
    g_stop = 0;
}
