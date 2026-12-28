// nbte_vehicle_cds.hpp - publish fuel, range and mileage from inside an HMI plugin (header only).
//
// Subscribes to the HMI's Car Data Service (sensors.fuel, driving.odometer) and keeps /dev/shmem/nbte/vehicle
// (nbte_vehicle.h) up to date, so any app or daemon can read the values without its own plugin:
//
//     #include "nbte_vehicle_cds.hpp"
//     nbte::vehicle::subscribe(app);     // a second or two after the plugin starts
//     nbte::vehicle::refresh();          // from the plugin's poll timer: writes changes, and once a minute anyway
//     nbte::vehicle::unsubscribe(app);   // when it stops
//
// Several plugins may publish at once: they write the same values with one write() each.
#ifndef NBTE_VEHICLE_CDS_HPP
#define NBTE_VEHICLE_CDS_HPP

#include "bmw_pluginapp.hpp"
#include "nbte_vehicle.h"

namespace nbte {
namespace vehicle {

const char* const kFuel = "sensors.fuel";
const char* const kOdometer = "driving.odometer";

struct State {
    nbte_vehicle last;
    bool on, changed;
    State() : on(false), changed(false) { nbte_vehicle_clear(&last); }
};

inline State& state() {
    static State s;
    return s;
}

inline bool onValue(void*, const bmw::BasicString<unsigned short>& value) {
    char text[200];
    const unsigned short* w = value.raw();
    unsigned n = 0;
    while (w && w[n] && n + 1 < sizeof text) { text[n] = w[n] < 0x80 ? (char)w[n] : '?'; n++; }
    text[n] = 0;
    State& s = state();
    nbte_vehicle next = s.last;
    if (!nbte_vehicle_from_cds(text, &next)) return true;
    if (next.fuel == s.last.fuel && next.range == s.last.range && next.odometer == s.last.odometer) return true;
    s.last = next;
    s.changed = true;
    return true;
}

// Writes a change, and the unchanged values once a minute so readers can tell a live publisher from a stale file.
inline void refresh() {
    State& s = state();
    if (!s.on || (!s.changed && !s.last.seq)) return;
    if (!s.changed && (long)time(0) - s.last.t < 60) return;
    s.changed = false;
    nbte_vehicle_write_to(0, &s.last);
}

inline void subscribe(bmw::PluginApp* app) {
    State& s = state();
    if (s.on) return;
    bmw::BasicString<char> fuel(kFuel), odometer(kOdometer);
    bmw::CdsDelegate d;
    d.object = app;
    d.stub = &onValue;
    app->cdsAddPropertyChangedEventHandler(fuel, 0, d);
    app->cdsAddPropertyChangedEventHandler(odometer, 0, d);
    s.on = true;
}

inline void unsubscribe(bmw::PluginApp* app) {
    State& s = state();
    if (!s.on) return;
    bmw::BasicString<char> fuel(kFuel), odometer(kOdometer);
    app->cdsRemovePropertyChangedEventHandler(fuel);
    app->cdsRemovePropertyChangedEventHandler(odometer);
    s.on = false;
}

}  // namespace vehicle
}  // namespace nbte

#endif
