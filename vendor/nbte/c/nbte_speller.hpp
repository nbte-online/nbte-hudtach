/* nbte_speller.hpp - type into the stock text field on screen: letters, delete and OK, as if the knob chose them.
 *
 * Why: a keyboard (USB, Bluetooth through an ESP32, a phone) can fill in our own screens, but the fields of the HMI
 * itself, and the <input> of a plugin, only know the knob and the touchpad. The letters here go through the same
 * function the knob uses, so the field, its suggestions and the plugin's `action` / `resultAction` behave as usual.
 *
 *   nbte::spellerInstall(log);                  once, after start; false on other firmware
 *   nbte::spellerType("BMW 330d");              any thread: UTF-8; '\b' deletes one character, '\f' all, '\n' is OK
 *   nbte::controllerWake();                     the HMI thread sleeps in its event queue: wake it
 *   void idle(void*) { nbte::spellerRun(); }    on the HMI thread, e.g. the idle function of nbte_controller.hpp
 *   nbte::spellerRemove(log);                   in the plugin's unload, before its code goes away
 *
 * Which field: the one shown last, if it is the round speller of the Latin and Cyrillic layouts (CHmiMatchSpeller, also
 * behind <input>) or the dial pad (CHmiDialSpeller). The field is seen when it opens: one already on screen at the
 * time of spellerInstall is not. The Asian spellers and the full keyboard matrix are not covered.
 * Rules: the HMI locks its fields while the car moves; a locked field gets nothing from here either. What was typed is
 * never logged, and what a field did not take is dropped when it closes, so it cannot land in the next one.
 * Only for the HmiMain3D build the addresses come from: its words are checked first. One plugin holds the hook at a
 * time (hmiSlotAction in nbte_hmithread.hpp). Host test: tests/test_speller.py.
 */
#ifndef NBTE_SPELLER_HPP
#define NBTE_SPELLER_HPP

#include "nbte_hmithread.hpp"

namespace nbte {
namespace {

/* The firmware (ID6 HmiMain3D): shown and hidden are shared by both spellers, the key and delete functions are not. */
const unsigned kSpellerShown = 0x4e2d18, kSpellerHidden = 0x4d97c8;
const unsigned kSpellerMatch = 0x2afbfb8, kSpellerDial = 0x2d0b720;               // the two vtables
const unsigned kSpellerShownSlot = 0x08, kSpellerHiddenSlot = 0x0c, kSpellerKeySlot = 0x64, kSpellerDeleteSlot = 0x90;
const FirmwareWord kSpellerWords[] = {
    {kSpellerShown, 0xe92d4df0u}, {kSpellerHidden, 0xe92d4df0u},                  // push {...}: their first instruction
    {kSpellerMatch + kSpellerKeySlot, 0x4da5b0u}, {kSpellerMatch + kSpellerDeleteSlot, 0x4d8e74u},
    {kSpellerDial + kSpellerKeySlot, 0xec13c8u}, {kSpellerDial + kSpellerDeleteSlot, 0xec3094u},
};

const int kSpellerLetter = -1, kSpellerOk = 1;   // the "special" argument of the key function

/* Text waiting for the HMI thread: one thread writes, the HMI thread reads. */
struct SpellerQueue {
    enum { kSize = 256 };
    volatile unsigned head, tail;
    unsigned short unit[kSize];
};

/* The next UTF-16 unit of UTF-8 `text`; moves `text` on. 0 at the end; a broken or four-byte character gives '?'. */
unsigned spellerDecode(const char*& text) {
    const unsigned char* c = reinterpret_cast<const unsigned char*>(text);
    unsigned first = *c, unit = first, extra = 0;
    if (!first) return 0;
    if (first >= 0xf0) extra = 3;
    else if (first >= 0xe0) { extra = 2; unit = first & 15; }
    else if (first >= 0xc0) { extra = 1; unit = first & 31; }
    else if (first >= 0x80) unit = '?';
    unsigned used = 1;
    for (; used <= extra && (c[used] & 0xc0) == 0x80; used++) unit = unit << 6 | (c[used] & 63);
    text += used;
    return used <= extra || extra == 3 ? '?' : unit;
}

/* Adds `text` whole or not at all: half a password is worse than none. True when it fits. */
bool spellerPut(SpellerQueue& queue, const char* text) {
    unsigned head = queue.head, room = SpellerQueue::kSize - (head - queue.tail);
    for (const char* c = text; unsigned unit = spellerDecode(c);) {
        if (!room--) return false;
        queue.unit[head++ % SpellerQueue::kSize] = static_cast<unsigned short>(unit);
    }
    __sync_synchronize();
    queue.head = head;
    return true;
}

/* The next unit, 0 when there is none. */
unsigned spellerTake(SpellerQueue& queue) {
    if (queue.head == queue.tail) return 0;
    __sync_synchronize();
    unsigned unit = queue.unit[queue.tail % SpellerQueue::kSize];
    queue.unit[queue.tail % SpellerQueue::kSize] = 0;   // may be a letter of a password
    queue.tail = queue.tail + 1;
    return unit;
}

#ifdef QNX_TARGET

typedef void (*SpellerState)(unsigned* field, unsigned state);
typedef unsigned (*SpellerKey)(unsigned* field, const unsigned short** text, int special, int active, int touch);
typedef unsigned (*SpellerDelete)(unsigned* field, unsigned all);

SpellerQueue g_spellerQueue;
unsigned* volatile g_spellerField;
volatile int g_spellerThread;

/* Word 0x5b is the list of states the field is shown for; an empty list points to itself. */
bool spellerOnScreen(const unsigned* field) {
    return field[0x5b] != reinterpret_cast<unsigned>(field + 0x5b);
}

/* The bytes the HMI sets while the car moves: its key function then lets nothing but "back" through. */
bool spellerLocked(const unsigned* field) {
    const unsigned char* bytes = reinterpret_cast<const unsigned char*>(field);
    return bytes[0xec] || bytes[0xed];
}

void spellerShown(unsigned* field, unsigned state) {
    reinterpret_cast<SpellerState>(kSpellerShown)(field, state);
    g_spellerThread = pthread_self();
    g_spellerField = field;
}

void spellerHidden(unsigned* field, unsigned state) {
    reinterpret_cast<SpellerState>(kSpellerHidden)(field, state);
    if (field != g_spellerField || spellerOnScreen(field)) return;
    g_spellerField = 0;
    while (spellerTake(g_spellerQueue)) {}
}

/* True while a field is on screen that takes letters now. */
bool spellerReady() {
    unsigned* field = g_spellerField;
    return field && !spellerLocked(field);
}

/* Queues UTF-8 `text` for the field; false without one, while it is locked, or when the text does not fit. */
bool spellerType(const char* text) {
    return spellerReady() && spellerPut(g_spellerQueue, text);
}

/* One letter, or OK. The text argument is a string of the firmware's C++ library: length, capacity and references
 * stand before the characters; -1 references make every copy a real one, so nothing keeps a pointer to this stack. */
unsigned spellerPress(unsigned* field, unsigned unit, int special) {
    struct { int length, capacity, references; unsigned short text[2]; } string = {
        special == kSpellerLetter ? 1 : 0, 1, -1, {static_cast<unsigned short>(unit), 0}};
    const unsigned short* text = string.text;
    if (special != kSpellerLetter) string.text[0] = 0;
    unsigned key = *reinterpret_cast<const unsigned*>(field[0] + kSpellerKeySlot);
    return reinterpret_cast<SpellerKey>(key)(field, &text, special, 1, 0) & 255;
}

/* Gives the queued text to the field. Call it on the HMI thread; on any other it does nothing. Returns how many keys
 * went in. */
int spellerRun() {
    if (g_spellerQueue.head == g_spellerQueue.tail || pthread_self() != g_spellerThread) return 0;
    int done = 0;
    /* OK may close the field and open the next one: look at it again before each key */
    while (unsigned* field = g_spellerField) {
        if (field[0] != kSpellerMatch && field[0] != kSpellerDial) break;
        if (spellerLocked(field)) break;
        unsigned unit = spellerTake(g_spellerQueue);
        if (!unit) return done;                          // emptying it below would lose a letter that comes right now
        if (unit == '\b' || unit == '\f') {
            unsigned erase = *reinterpret_cast<const unsigned*>(field[0] + kSpellerDeleteSlot);
            reinterpret_cast<SpellerDelete>(erase)(field, unit == '\f');
        } else {
            spellerPress(field, unit, unit == '\n' ? kSpellerOk : kSpellerLetter);
        }
        done++;
    }
    while (spellerTake(g_spellerQueue)) {}
    return done;
}

/* Points one vtable entry to `mine` (install) or back to `stock`. False while another loaded plugin holds it. */
bool spellerHook(unsigned slot, unsigned stock, unsigned mine, bool install) {
    MappedReader mapped;
    unsigned word, now = *reinterpret_cast<const unsigned*>(slot);
    HmiSlotAction action = hmiSlotAction(now, stock, mine, install, mapped(now & ~3u, &word));
    if (action == kHmiSlotRefuse) return false;
    if (action == kHmiSlotKeep) return true;
    unsigned value = install ? mine : stock;
    remapCodeWords(slot & ~0xfffu, &slot, &value, 1);
    return *reinterpret_cast<const unsigned*>(slot) == value;
}

/* All four entries: shown and hidden of both spellers. */
bool spellerHooks(bool install) {
    const unsigned tables[] = {kSpellerMatch, kSpellerDial};
    bool done = true;
    for (int i = 0; i < 2; i++) {
        unsigned shown = reinterpret_cast<unsigned>(&spellerShown), hidden = reinterpret_cast<unsigned>(&spellerHidden);
        done = spellerHook(tables[i] + kSpellerShownSlot, kSpellerShown, shown, install) && done;
        done = spellerHook(tables[i] + kSpellerHiddenSlot, kSpellerHidden, hidden, install) && done;
    }
    return done;
}

/* Starts watching for text fields. False on other firmware or while another loaded plugin does it; `log` (may be 0)
 * gets one line. */
bool spellerInstall(void (*log)(const char*)) {
    unsigned bad = 0;
    if (!firmwareMatches(kSpellerWords, sizeof kSpellerWords / sizeof kSpellerWords[0], &bad)) {
        hmiThreadLog(log, "speller: other firmware at %08x", bad);
        return false;
    }
    bool done = spellerHooks(true);
    if (!done) spellerHooks(false);
    hmiThreadLog(log, done ? "speller: on" : "speller: held by another plugin", 0);
    return done;
}

/* Gives the entries back. Call it before the plugin's code goes away. */
void spellerRemove(void (*log)(const char*)) {
    g_spellerField = 0;
    unsigned bad = 0;
    if (!firmwareMatches(kSpellerWords, sizeof kSpellerWords / sizeof kSpellerWords[0], &bad)) return;
    hmiThreadLog(log, spellerHooks(false) ? "speller: off" : "speller: remap back failed", 0);
}

#endif  // QNX_TARGET

}   // namespace
}   // namespace nbte

#endif  // NBTE_SPELLER_HPP
