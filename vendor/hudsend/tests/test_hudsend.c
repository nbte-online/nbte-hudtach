/* test_hudsend.c - host tests for hudsend against a fake DSI broker that answers like DSYSMOSTServer. */
#include <stdio.h>
#include "hudsend.h"

static int g_failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)

/* ---- fake broker ------------------------------------------------------------------------------------------ */

#define FAKE_CLIENT  0x00C0FFEEu
#define FAKE_DEVICE  0x0110
#define KOMBI_DEVICE 0x0102
#define MAX_BYTES    512
#define MAX_RECORDS  64

struct buffer { uint8_t bytes[MAX_BYTES]; int length, position; };
struct record { uint32_t id; struct buffer data; };

static struct {
    void (*on_connected)(void *);
    void (*on_disconnected)(void *);
    void (*on_response)(void *, void *, const void *);
    struct buffer writing;
    struct record requests[MAX_RECORDS];
    int request_count;
    struct record events[MAX_RECORDS];
    int event_head, event_count;
    int stopped;
    int reply_op;              /* op the cluster answers with */
    int only_tx4;              /* the cluster refuses type 0 with ErrorAck code 41 (a MINI F5x) */
    int connect_keys;          /* 0: never report the target as up */
    void (*on_internal)(void *, int, int);
    void (*on_process)(int n); /* test hook: called after the n-th (from 1) message request */
    int processed;
    int wakeups, bad_wakeups;
} fake;

#define FAKE_CHANNEL  77
#define EV_WAKE       0xFFFFFFFFu   /* fake only: a posted internal event */

static void put(struct buffer *b, const void *data, int size, int align)
{
    while (align > 1 && b->length % align)
        b->bytes[b->length++] = 0;
    memcpy(b->bytes + b->length, data, (size_t)size);
    b->length += size;
}

static void put32(struct buffer *b, uint32_t v) { put(b, &v, 4, 4); }
static void put16(struct buffer *b, uint16_t v) { put(b, &v, 2, 2); }
static void put8(struct buffer *b, uint8_t v)   { put(b, &v, 1, 1); }

static int take(struct buffer *b, void *data, int size, int align)
{
    while (align > 1 && b->position % align)
        b->position++;
    if (b->position + size > b->length)
        return -1;
    memcpy(data, b->bytes + b->position, (size_t)size);
    b->position += size;
    return 0;
}

static uint32_t take32(struct buffer *b) { uint32_t v = 0; take(b, &v, 4, 4); return v; }
static uint16_t take16(struct buffer *b) { uint16_t v = 0; take(b, &v, 2, 2); return v; }
static uint8_t take8(struct buffer *b)   { uint8_t v = 0; take(b, &v, 1, 1); return v; }

static void set_error(void *stream, int error) { memcpy((char *)stream + HS_STREAM_ERROR, &error, sizeof error); }

static void fake_init(void) {}
static int fake_client_init(void *app, const char *name, const char *role, int major, int minor)
{
    (void)app;
    return strcmp(name, "DSYSMOSTServer") || strcmp(role, "MOSTSubSystem") || major != 4 || minor != 5;
}
static int fake_client_stop(void *app, int unused) { (void)app; (void)unused; fake.stopped = 1; return 0; }
static void fake_client_free(void *app) { (void)app; }
static int fake_send_register(void *app, const uint32_t *ids, int count, uint32_t session)
{
    (void)app; (void)session;
    return count == 12 && ids[0] == 0x80000000u ? 0 : -1;
}
static int fake_set_notification(void *app, uint32_t id) { (void)app; (void)id; return 0; }
static uint32_t fake_create_id(void) { static uint32_t id = 100; return ++id; }
static void fake_open(void *stream) { memset(stream, 0, HS_STREAM_BYTES); memset(&fake.writing, 0, sizeof fake.writing); }
static void fake_close(void *stream) { (void)stream; }
static int fake_write(void *stream, const void *data, int size, int align)
{
    (void)stream;
    put(&fake.writing, data, size, align);
    return 0;
}
static int fake_write_string(void *stream, const char **text)
{
    uint32_t length = (uint32_t)strlen(*text);
    (void)stream;
    put32(&fake.writing, length);
    put(&fake.writing, *text, (int)length, 1);
    return 0;
}

static struct buffer *g_reading;
static int fake_read(void *stream, void *data, int size, int align)
{
    if (take(g_reading, data, size, align) != 0)
        set_error(stream, 1);
    return 0;
}

static void set_callback(void *app, unsigned offset, void *function)
{
    (void)app;
    if (offset == HS_APP_ON_CONNECTED) fake.on_connected = (void (*)(void *))function;
    if (offset == HS_APP_ON_DISCONNECTED) fake.on_disconnected = (void (*)(void *))function;
    if (offset == HS_APP_ON_RESPONSE) fake.on_response = (void (*)(void *, void *, const void *))function;
    if (offset == HS_APP_ON_INTERNAL) fake.on_internal = (void (*)(void *, int, int))function;
}

static struct buffer *queue_event(uint32_t id)
{
    struct record *e = &fake.events[fake.event_count++];
    memset(e, 0, sizeof *e);
    e->id = id;
    return &e->data;
}

static void queue_message(uint8_t fblock, uint8_t instance, uint16_t function, uint8_t operation, uint32_t status,
                          const uint8_t *data, uint32_t length)
{
    struct buffer *b = queue_event(0x80000001u);
    put32(b, 0);
    put32(b, 2);                       /* kind: received */
    put32(b, status);
    put16(b, FAKE_DEVICE);
    put16(b, KOMBI_DEVICE);
    put8(b, fblock);
    put8(b, instance);
    put16(b, function);
    put8(b, operation);
    put32(b, 0);
    put32(b, length);
    put(b, data, (int)length, 1);
}

/* What DSYSMOSTServer does with each request. */
static void react(uint32_t id, struct buffer request)
{
    if (id == 0x0F) {
        struct buffer *b = queue_event(0x80000000u);
        put32(b, FAKE_CLIENT);
        put16(b, FAKE_DEVICE);
    } else if (id == 0x01 && fake.connect_keys) {
        uint32_t n, i;
        struct buffer *b;
        take32(&request);
        n = take32(&request);
        b = queue_event(0x80000003u);
        put32(b, n);
        for (i = 0; i < n; i++) {
            put16(b, KOMBI_DEVICE);
            put16(b, take16(&request));
        }
    } else if (id == 0x02) {
        uint8_t fblock, instance, operation, data[HS_MAX_DATA];
        uint16_t function;
        uint32_t length, tx;
        take32(&request);
        tx = take32(&request);
        take32(&request); take32(&request);
        take16(&request); take16(&request);
        fblock = take8(&request);
        instance = take8(&request);
        function = take16(&request);
        operation = take8(&request);
        take32(&request);
        length = take32(&request);
        take(&request, data, (int)length, 1);
        (void)operation;
        queue_message(0x52, 0, 0xCFF, 0xC, 0, data, 0);                    /* unrelated traffic */
        queue_message(fblock, instance, function, 0xC, 4, data, 0);       /* transmission status */
        if (fake.only_tx4 && tx != 4) {
            uint8_t refusal[4] = { data[0], data[1], 0x41, 0 };
            queue_message(fblock, instance, function, 0x9, 0, refusal, 3);
        } else {
            queue_message(fblock, instance, function, (uint8_t)fake.reply_op, 0, data, length);
        }
    }
}

static int fake_send_request(void *app, uint32_t id, uint32_t session, void *stream)
{
    struct record *r = &fake.requests[fake.request_count++];
    (void)app; (void)session; (void)stream;
    r->id = id;
    r->data = fake.writing;
    react(id, fake.writing);
    if (id == 0x02 && fake.on_process)
        fake.on_process(++fake.processed);
    return (int)session;
}

static int fake_client_run(void *app)
{
    uint32_t stream[HS_STREAM_BYTES / 4];
    uint8_t event[16];
    int channel = FAKE_CHANNEL;
    memcpy((char *)app + HS_APP_CHANNEL, &channel, sizeof channel);
    fake.on_connected(app);
    while (!fake.stopped && fake.event_head < fake.event_count) {
        struct record *e = &fake.events[fake.event_head++];
        uint32_t type = 0;
        if (e->id == EV_WAKE) {
            if (fake.on_internal)
                fake.on_internal(app, 0, 0);
            continue;
        }
        memset(stream, 0, sizeof stream);
        memcpy(event + HS_EVENT_TYPE, &type, 4);
        memcpy(event + HS_EVENT_ID, &e->id, 4);
        g_reading = &e->data;
        fake.on_response(app, stream, event);
    }
    return 0;
}

static int fake_post_internal(int channel, int zero, int kind, int a, int b)
{
    (void)a; (void)b;
    if (channel != FAKE_CHANNEL || zero != 0 || kind == -10)
        fake.bad_wakeups++;
    fake.wakeups++;
    queue_event(EV_WAKE);
    return 0;
}

static const struct hs_dsi g_fake_dsi = {
    fake_init, fake_client_init, fake_client_run, fake_client_stop, fake_client_free, fake_send_register,
    fake_set_notification, fake_send_request, fake_create_id, fake_open, fake_close, fake_write, fake_read,
    fake_write_string, fake_post_internal, set_callback,
};

static void reset(int reply_op, int connect_keys)
{
    memset(&fake, 0, sizeof fake);
    fake.reply_op = reply_op;
    fake.connect_keys = connect_keys;
}

static struct hs_message message(const char *text)
{
    struct hs_message m;
    CHECK(hs_parse_message(text, &m) == 0);
    return m;
}

/* ---- tests ----------------------------------------------------------------------------------------------- */

static void test_parse(void)
{
    struct hs_message m;
    CHECK(hs_parse_message("2:220:0020", &m) == 0);
    CHECK(m.instance == 2 && m.function == 0x220 && m.operation == 6 && m.length == 2 && m.data[1] == 0x20);
    CHECK(hs_parse_message("0:204:2:", &m) == 0);
    CHECK(m.instance == 0 && m.function == 0x204 && m.operation == 2 && m.length == 0);
    CHECK(hs_parse_message("0:204:", &m) == 0 && m.length == 0 && m.operation == 6);
    CHECK(hs_parse_message("0:1000:00", &m) != 0);     /* function is 12 bits */
    CHECK(hs_parse_message("0:204:10:00", &m) != 0);   /* op is 4 bits */
    CHECK(hs_parse_message("0:204:0", &m) != 0);       /* odd hex */
    CHECK(hs_parse_message("0:204:zz", &m) != 0);
    CHECK(hs_parse_message("204", &m) != 0);
    CHECK(hs_parse_message(":204:00", &m) != 0);
}

static void test_sends_each_message_after_the_previous_answer(void)
{
    struct hs_message m[3];
    struct buffer request;
    m[0] = message("2:220:0020");
    m[1] = message("2:204:001701");
    m[2] = message("0:204:001701");
    reset(0xD, 1);
    CHECK(hs_run(&g_fake_dsi, m, 3, "nbte-hudsend", 0) == HS_OK);

    /* name, register keys, three messages, unregister */
    CHECK(fake.request_count == 6);
    CHECK(fake.requests[0].id == 0x0F && fake.requests[1].id == 0x01 && fake.requests[5].id == 0x05);
    CHECK(fake.requests[2].id == 0x02 && fake.requests[3].id == 0x02 && fake.requests[4].id == 0x02);
    CHECK(fake.stopped);

    request = fake.requests[1].data;                    /* client, [0x8202, 0x8200] */
    CHECK(take32(&request) == FAKE_CLIENT && take32(&request) == 2);
    CHECK(take16(&request) == 0x8202 && take16(&request) == 0x8200);

    request = fake.requests[2].data;                    /* first message, field by field */
    CHECK(take32(&request) == FAKE_CLIENT);
    CHECK(take32(&request) == 0 && take32(&request) == 1 && take32(&request) == 0);
    CHECK(take16(&request) == KOMBI_DEVICE && take16(&request) == FAKE_DEVICE);
    CHECK(take8(&request) == 0x82 && take8(&request) == 2 && take16(&request) == 0x220 && take8(&request) == 6);
    CHECK(take32(&request) == (FAKE_CLIENT & 0xFFFF));
    CHECK(take32(&request) == 2 && take8(&request) == 0x00 && take8(&request) == 0x20);
    CHECK(request.position == request.length);
    CHECK(request.length == 38);                        /* 4*4 + 2+2+1+1+2+1 + pad 3 + 4 + 4 + 2 */
}

static void test_error_answers_are_counted(void)
{
    struct hs_message m[2];
    m[0] = message("0:204:001701");
    m[1] = message("0:220:0020");
    reset(0x9, 1);
    CHECK(hs_run(&g_fake_dsi, m, 2, "nbte-hudsend", 0) == HS_SOME_FAILED);
    CHECK(fake.request_count == 5);                     /* both still sent */
}

static uint32_t sent_transmission(int request)
{
    struct buffer b = fake.requests[request].data;
    take32(&b);
    return take32(&b);
}

static void test_code_41_switches_to_transmission_type_4(void)
{
    struct hs_message m[2];
    m[0] = message("0:c04:001f01");
    m[1] = message("0:204:001701");
    reset(0xD, 1);
    fake.only_tx4 = 1;
    hs_transmission(0, 0);
    CHECK(hs_run(&g_fake_dsi, m, 2, "nbte-hudsend", 0) == HS_OK);
    CHECK(fake.request_count == 6);                     /* name, keys, c04 (0), c04 again (4), 204 (4), unregister */
    CHECK(sent_transmission(2) == 0 && sent_transmission(3) == 4 && sent_transmission(4) == 4);
    CHECK(hs_transmission_in_use() == 4);

    reset(0xD, 1);                                      /* a cluster that takes 0 is never switched */
    hs_transmission(0, 0);
    CHECK(hs_run(&g_fake_dsi, m, 2, "nbte-hudsend", 0) == HS_OK);
    CHECK(sent_transmission(2) == 0 && sent_transmission(3) == 0 && hs_transmission_in_use() == 0);

    reset(0x9, 1);                                      /* other refusals do not switch either */
    hs_transmission(0, 0);
    CHECK(hs_run(&g_fake_dsi, m, 2, "nbte-hudsend", 0) == HS_SOME_FAILED);
    CHECK(fake.request_count == 5 && hs_transmission_in_use() == 0);

    reset(0xD, 1);                                      /* -x 0: fixed */
    fake.only_tx4 = 1;
    hs_transmission(0, 1);
    CHECK(hs_run(&g_fake_dsi, m, 2, "nbte-hudsend", 0) == HS_SOME_FAILED);
    CHECK(fake.request_count == 5 && hs_transmission_in_use() == 0);
    hs_transmission(0, 0);
}

static void test_target_never_up_is_a_setup_failure(void)
{
    struct hs_message m = message("0:204:001701");
    reset(0xD, 0);
    CHECK(hs_run(&g_fake_dsi, &m, 1, "nbte-hudsend", 0) == HS_SETUP_FAILED);
    CHECK(fake.request_count == 2);                     /* nothing sent to the cluster */
}

static void test_client_name_is_sent(void)
{
    struct hs_message m = message("2:220:0020");
    struct buffer request;
    char name[32] = { 0 };
    uint32_t length;
    reset(0xD, 1);
    hs_run(&g_fake_dsi, &m, 1, "nbte-hudsend", 0);
    request = fake.requests[0].data;
    length = take32(&request);
    CHECK(length == 12);
    take(&request, name, (int)length, 1);
    CHECK(!strcmp(name, "nbte-hudsend"));
}

static void test_host_mode_registers_the_fblock_and_sends_without_waiting(void)
{
    struct hs_message m[2];
    struct buffer request;
    m[0] = message("1:c01:c:0101");
    m[1] = message("1:c03:c:01000000000002");
    reset(0xD, 0);                                      /* no connect event: a hosted FBlock needs none */
    hs_host(0xCA, KOMBI_DEVICE);
    CHECK(hs_run(&g_fake_dsi, m, 2, "nbte-hudsend", 0) == HS_OK);
    hs_control(0x82);

    /* name, register device, two messages, unregister device */
    CHECK(fake.request_count == 5);
    CHECK(fake.requests[0].id == 0x0F && fake.requests[1].id == 0x00 && fake.requests[4].id == 0x04);
    CHECK(fake.requests[2].id == 0x02 && fake.requests[3].id == 0x02);
    CHECK(fake.stopped);

    request = fake.requests[1].data;                    /* client, [0xCA01] */
    CHECK(take32(&request) == FAKE_CLIENT && take32(&request) == 1 && take16(&request) == 0xCA01);

    request = fake.requests[2].data;
    CHECK(take32(&request) == FAKE_CLIENT);
    take32(&request); take32(&request); take32(&request);
    CHECK(take16(&request) == KOMBI_DEVICE && take16(&request) == FAKE_DEVICE);
    CHECK(take8(&request) == 0xCA && take8(&request) == 1 && take16(&request) == 0xC01 && take8(&request) == 0xC);
}

static void test_control_of_another_fblock(void)
{
    struct hs_message m = message("0:204:001701");
    struct buffer request;
    reset(0xD, 1);
    hs_control(0x52);
    CHECK(hs_run(&g_fake_dsi, &m, 1, "nbte-hudsend", 0) == HS_OK);
    hs_control(0x82);
    request = fake.requests[1].data;
    CHECK(fake.requests[1].id == 0x01);
    CHECK(take32(&request) == FAKE_CLIENT && take32(&request) == 1 && take16(&request) == 0x5200);
}

/* Stream mode: A goes out at once; B and C arrive while A is in flight, so only C follows; then the end. */
static void stream_script(int n)
{
    if (n == 1) {
        CHECK(hs_stream_offer("2:21B:01020304") == 0);          /* B */
        CHECK(hs_stream_offer("2:220:0020 2:204:002001") == 0); /* C replaces B */
        CHECK(hs_stream_offer("2:204:zz") != 0);                /* malformed: not handed over */
    } else if (n == 3) {
        CHECK(hs_stream_offer("") == 0);                         /* the end */
    }
}

static void test_stream_newest_batch_wins_and_one_session(void)
{
    static const uint8_t instances[] = { 2 };
    struct buffer request;
    reset(0xD, 1);
    hs_stream_prepare(&g_fake_dsi);
    CHECK(hs_stream_offer("2:220:0020") == 0);                   /* A, before the session is up */
    fake.on_process = stream_script;
    CHECK(hs_stream_run(&g_fake_dsi, instances, 1, "nbte-hudtach", 0) == HS_OK);
    /* name, register, A, C (two messages), unregister: B never went out */
    CHECK(fake.request_count == 6);
    CHECK(fake.requests[1].id == 0x01 && fake.requests[5].id == 0x05 && fake.stopped);
    request = fake.requests[3].data;
    take32(&request); take32(&request); take32(&request); take32(&request); take16(&request); take16(&request);
    CHECK(take8(&request) == 0x82 && take8(&request) == 2 && take16(&request) == 0x220);
    request = fake.requests[4].data;
    take32(&request); take32(&request); take32(&request); take32(&request); take16(&request); take16(&request);
    take8(&request); take8(&request);
    CHECK(take16(&request) == 0x204);
    CHECK(fake.wakeups == 3 && fake.bad_wakeups == 0);           /* B, C, the end; A came before the loop ran */
}

static void test_stream_unregistered_instance_is_skipped(void)
{
    static const uint8_t instances[] = { 2 };
    reset(0xD, 1);
    hs_stream_prepare(&g_fake_dsi);
    CHECK(hs_stream_offer("0:204:002001 2:204:002001") == 0);
    CHECK(hs_stream_offer("") == 0);
    CHECK(hs_stream_run(&g_fake_dsi, instances, 1, "nbte-hudtach", 0) == HS_SOME_FAILED);
}

int main(void)
{
    test_parse();
    test_sends_each_message_after_the_previous_answer();
    test_error_answers_are_counted();
    test_code_41_switches_to_transmission_type_4();
    test_target_never_up_is_a_setup_failure();
    test_client_name_is_sent();
    test_host_mode_registers_the_fblock_and_sends_without_waiting();
    test_control_of_another_fblock();
    test_stream_newest_batch_wins_and_one_session();
    test_stream_unregistered_instance_is_skipped();
    printf(g_failures ? "%d check(s) failed\n" : "all hudsend tests passed\n", g_failures);
    return g_failures != 0;
}
