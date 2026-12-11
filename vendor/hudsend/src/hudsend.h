/* hudsend.h - send MOST HUDTerminal (FBlock 0x82) functions from the head unit through the stock DSI broker.
 *
 * Flow (all on the DSI thread, one message in flight at a time):
 *   connected               -> register for events, request 0x0F "client name"
 *   0x80000000 client       -> request 0x01 "register device controls" for each FBlock key we address
 *   0x80000003 connect      -> every key is up: send the first message (request 0x02)
 *   0x80000001 message      -> reply to the message in flight: ResultAck = ok, ErrorAck/Error = failed; next
 *   all answered            -> request 0x05 "unregister device controls", stop the client loop
 *
 * Request and event layouts follow the head unit's own serializers in libimp_sys_most_base_nbt
 * (DSYSMOSTServer::WriteRequest*ArgList, DSYSMOSTTypes::DSIWriteMessageType): natural alignment for every
 * integer, a buffer is a u32 length followed by raw bytes.
 */
#ifndef HUDSEND_H
#define HUDSEND_H

#include "qnxmini.h"

#define HS_APP_BYTES     460      /* DSI client application object */
#define HS_STREAM_BYTES  64       /* DSI stream object */
#define HS_STREAM_ERROR  0x14     /* int in a stream: non-zero after a failed read or write */
#define HS_EVENT_TYPE    4        /* u32 in a response event: 0x201 invalid, 0x204/0x205 rejected */
#define HS_EVENT_ID      8        /* u32 in a response event: what the payload is */

/* Callback slots in the application object (4-byte pointers on the head unit). */
#define HS_APP_ON_CONNECTED    0xCC
#define HS_APP_ON_DISCONNECTED 0xD0
#define HS_APP_ON_RESPONSE     0xD4
#define HS_APP_ON_INTERNAL     0xD8   /* void (*)(void *app, int a, int b): DSIPostInternalEvent landed */
#define HS_APP_ON_EXIT_LOOP    0xDC
#define HS_APP_CHANNEL         0xB0   /* int: the client's receive channel, made by DSIClientRun */

#define HS_HUD_TERMINAL  0x82
#define HS_OP_START_RESULT_ACK 0x6
#define HS_MAX_DATA      244
#define HS_MAX_MESSAGES  64

/* libsys_dsi_base entry points, bound at run time (main) or faked (host tests). */
struct hs_dsi {
    void (*Init)(void);
    int (*ClientInit)(void *app, const char *interface_name, const char *role, int major, int minor);
    int (*ClientRun)(void *app);
    int (*ClientStop)(void *app, int unused);
    void (*ClientFree)(void *app);
    int (*ClientSendRegister)(void *app, const uint32_t *ids, int count, uint32_t session);
    int (*ClientSetNotification)(void *app, uint32_t id);
    int (*ClientSendRequest)(void *app, uint32_t id, uint32_t session, void *stream);
    uint32_t (*CreateId)(void);
    void (*Open)(void *stream);
    void (*Close)(void *stream);
    int (*Write)(void *stream, const void *data, int size, int align);
    int (*Read)(void *stream, void *data, int size, int align);
    int (*WriteString2)(void *stream, const char **text);
    /* Wake the client loop from another thread: a pulse on `channel`; the loop calls HS_APP_ON_INTERNAL(app, a, b). */
    int (*PostInternalEvent)(int channel, int zero, int kind, int a, int b);
    void (*SetCallback)(void *app, unsigned offset, void *function);
};

struct hs_message {
    uint8_t instance;             /* 0 cluster, 2 head-up display */
    uint16_t function;
    uint8_t operation;
    uint16_t length;
    uint8_t data[HS_MAX_DATA];
};

enum hs_result { HS_OK = 0, HS_SOME_FAILED = 1, HS_SETUP_FAILED = 2, HS_TIMEOUT = 3 };

/* "INST:FKT:HEX" or "INST:FKT:OP:HEX" (hex numbers, HEX may be empty) -> 0, or -1 when malformed. */
int hs_parse_message(const char *text, struct hs_message *out);

/* Host FBlock `fblock` on the head unit and send its messages (Status and the like, no replies) to node `target`.
 * Without this call hs_run controls HUDTerminal on the node that hosts it; hs_control picks another FBlock. */
void hs_host(uint8_t fblock, uint16_t target);
void hs_control(uint8_t fblock);

/* The DSI transmission type of the messages sent (default 0). Unless `fixed`, a message refused with MOST error
 * code 0x41 ("not available") while type 0 is in use is sent again with type 4, and type 4 stays for the rest of
 * the process: some MINI clusters take only 4, the stock navigation's own type. hs_transmission_in_use says which. */
void hs_transmission(uint32_t type, int fixed);
uint32_t hs_transmission_in_use(void);
/* on: each message goes out without waiting for the cluster's reply (replies and errors are not counted).
 * Faster (the 6WA answers ~4 a second), at the risk of the cluster dropping some. */
void hs_no_wait(int on);

/* Send every message in order, each after the previous one was answered. Returns an hs_result. */
int hs_run(const struct hs_dsi *dsi, const struct hs_message *messages, int count, const char *client_name,
           int verbose);

/* Stream mode: one MOST session that stays open and sends batches as they come.
 * hs_stream_offer (any thread) hands over one batch: messages separated by spaces, as on the command line.
 * The newest batch wins: a batch that arrives while another is still being sent replaces any batch still
 * waiting. An empty line ends the session once the batch still waiting, if any, went out. Returns 0, or -1 for a malformed line (nothing handed over). */
int hs_stream_offer(const char *line);

/* Call once before the thread that calls hs_stream_offer starts. */
void hs_stream_prepare(const struct hs_dsi *dsi);

/* Run stream mode for HUDTerminal instances `instances` (the keys must be up before the first batch goes out).
 * Returns HS_OK after an empty line, HS_SETUP_FAILED when the session could not start or broke. */
int hs_stream_run(const struct hs_dsi *dsi, const uint8_t *instances, int count, const char *client_name,
                  int verbose);

#endif
