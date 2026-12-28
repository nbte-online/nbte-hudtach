/* nbte_vehicle.h - fuel, range and mileage of the car, shared in RAM between apps (header only, C and C++).
 *
 * One publisher (a plugin that listens to the HMI's Car Data Service, see nbte_vehicle_cds.hpp) writes the values to
 * /dev/shmem/nbte/vehicle; any app or daemon reads them with nbte_vehicle_read(). One line, replaced with one write():
 *
 *     v=1 seq=7 t=1765400000 fuel=46 range=542 odometer=123456
 *
 *   fuel      litres in the tank, CDS sensors.fuel "tanklevel"
 *   range     how far the car thinks it can go, CDS sensors.fuel "range"
 *   odometer  the mileage, CDS driving.odometer
 *
 * -1 = the car has not sent it, or sent something impossible. The emulator answers sensors.fuel; it accepts a
 * subscription to driving.odometer but never sends a value, so the mileage is NOT yet checked on a car. Neither is
 * the unit of range and mileage on a car that is set to miles.
 * Integer arithmetic only, no float formatting (the unit's minimal C library).
 */
#ifndef NBTE_VEHICLE_H
#define NBTE_VEHICLE_H

#include "nbte_drive.h"                  /* nbte_drive_find_int: whole numbers in JSON and key=value text */

#ifdef __cplusplus
extern "C" {
#endif

#define NBTE_VEHICLE_PATH NBTE_DRIVE_DIR "/vehicle"
#define NBTE_VEHICLE_MAX_FUEL     200L
#define NBTE_VEHICLE_MAX_RANGE    3000L
#define NBTE_VEHICLE_MAX_ODOMETER 3000000L

struct nbte_vehicle {
    long fuel, range, odometer;          /* -1 when not known */
    unsigned long seq;
    long t;                              /* time(NULL) of the write */
};

static inline void nbte_vehicle_clear(struct nbte_vehicle *v)
{
    v->fuel = v->range = v->odometer = -1;
    v->seq = 0;
    v->t = 0;
}

/* The number after `key`, or -1 when it is missing or outside 0..max. */
static inline long nbte_vehicle_number(const char *text, const char *key, long max)
{
    long v;
    return nbte_drive_find_int(text, key, &v) && v >= 0 && v <= max ? v : -1;
}

/* One CDS value, {"fuel":{"range":542,"reserve":0,"tanklevel":46}} or {"odometer":123456}. An error answer
   ({"error":400}) changes nothing. 1 when a field was in it. */
static inline int nbte_vehicle_from_cds(const char *json, struct nbte_vehicle *v)
{
    long any;
    int found = 0;
    if (nbte_drive_find_int(json, "\"tanklevel\"", &any))
        v->fuel = nbte_vehicle_number(json, "\"tanklevel\"", NBTE_VEHICLE_MAX_FUEL), found = 1;
    if (nbte_drive_find_int(json, "\"range\"", &any))
        v->range = nbte_vehicle_number(json, "\"range\"", NBTE_VEHICLE_MAX_RANGE), found = 1;
    if (nbte_drive_find_int(json, "\"odometer\"", &any))
        v->odometer = nbte_vehicle_number(json, "\"odometer\"", NBTE_VEHICLE_MAX_ODOMETER), found = 1;
    return found;
}

static inline int nbte_vehicle_format(const struct nbte_vehicle *v, char *out, size_t cap)
{
    int n = snprintf(out, cap, "v=1 seq=%lu t=%ld fuel=%ld range=%ld odometer=%ld", v->seq, v->t, v->fuel, v->range,
                     v->odometer);
    return n > 0 && (size_t)n < cap ? n : -1;
}

/* One line of the file; 1 when it is a v=1 line. */
static inline int nbte_vehicle_parse(const char *text, struct nbte_vehicle *v)
{
    long n;
    nbte_vehicle_clear(v);
    if (!text || strncmp(text, "v=1 ", 4))
        return 0;
    if (nbte_drive_find_int(text, "seq=", &n)) v->seq = (unsigned long)n;
    if (nbte_drive_find_int(text, "t=", &n)) v->t = n;
    v->fuel = nbte_vehicle_number(text, "fuel=", NBTE_VEHICLE_MAX_FUEL);
    v->range = nbte_vehicle_number(text, "range=", NBTE_VEHICLE_MAX_RANGE);
    v->odometer = nbte_vehicle_number(text, "odometer=", NBTE_VEHICLE_MAX_ODOMETER);
    return 1;
}

/* Publish to `path` (0: NBTE_VEHICLE_PATH); seq and t are filled in. 0: ok. */
static inline int nbte_vehicle_write_to(const char *path, struct nbte_vehicle *v)
{
    char line[128];
    int fd, n, ok;
    if (!path) {
        path = NBTE_VEHICLE_PATH;
        mkdir(NBTE_DRIVE_DIR, 0775);
    }
    v->seq++;
    v->t = (long)time(0);
    n = nbte_vehicle_format(v, line, sizeof line - 1);
    if (n < 0)
        return -1;
    line[n++] = '\n';
    fd = open(path, O_WRONLY | O_CREAT, 0644);
    if (fd < 0)
        return -1;
    ok = write(fd, line, (size_t)n) == n && ftruncate(fd, n) == 0;
    close(fd);
    return ok ? 0 : -1;
}

/* Read `path` (0: NBTE_VEHICLE_PATH). 1 when the publisher is alive: the line is at most max_age_s seconds old
   (max_age_s <= 0: any age); it is rewritten once a minute. Otherwise 0 and every value is -1. */
static inline int nbte_vehicle_read_from(const char *path, long max_age_s, struct nbte_vehicle *v)
{
    char text[160];
    long age;
    int fd = open(path ? path : NBTE_VEHICLE_PATH, O_RDONLY), n;
    nbte_vehicle_clear(v);
    if (fd < 0)
        return 0;
    n = (int)read(fd, text, sizeof text - 1);
    close(fd);
    if (n <= 0)
        return 0;
    text[n] = 0;
    if (!nbte_vehicle_parse(text, v))
        return 0;
    age = (long)time(0) - v->t;
    if (max_age_s <= 0 || (age >= -5 && age <= max_age_s))
        return 1;
    nbte_vehicle_clear(v);
    return 0;
}

static inline int nbte_vehicle_read(long max_age_s, struct nbte_vehicle *v)
{
    return nbte_vehicle_read_from(0, max_age_s, v);
}

#ifdef __cplusplus
}
#endif

#endif
