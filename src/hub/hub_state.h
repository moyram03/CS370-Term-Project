#ifndef HUB_STATE_H
#define HUB_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../common/sample.h"

/*
 * The hub's decisions about incoming samples (Mechanism E): is a sample
 * well-formed, did readings get lost or a reader restart, which humidity and
 * air temperature samples belong together, is a sensor stale, and is the
 * surface reading fresh enough to use. Pure logic: no I/O and no clocks.
 * The caller passes in a monotonic time in nanoseconds with every call, so
 * the logic can be tested without waiting.
 */

/* The three sensors, as slots in the arrays below. */
enum {
    HUB_SENSOR_RH       = 0,  /* SENSOR_SI7021_HUMIDITY */
    HUB_SENSOR_AIR_TEMP = 1,  /* SENSOR_SI7021_TEMP */
    HUB_SENSOR_SURFACE  = 2,  /* SENSOR_DS18B20_TEMP */
    HUB_SENSORS         = 3
};

/*
 * Sequence numbers are tracked per reader process, not per sensor: the
 * Si7021 reader uses one counter for both of its samples (humidity is n,
 * air temperature is n+1), so those two sensors are one stream.
 */
enum {
    HUB_STREAM_SI7021  = 0,
    HUB_STREAM_DS18B20 = 1,
    HUB_STREAMS        = 2
};

/* Slot for a sample_t.sensor value, or -1 if it is not a known sensor. */
int hub_sensor_index(uint8_t sensor);

/* Short names for log lines: "si7021_rh", "si7021_temp", "ds18b20". */
const char *hub_sensor_name(int index);

/* The stream a sensor slot belongs to, and its name ("si7021", "ds18b20"). */
int hub_stream_of(int sensor_index);
const char *hub_stream_name(int stream);

/*
 * True if `s` is well-formed: a known sensor, a known status, reserved bytes
 * all 0, and a finite value when the status is SAMPLE_OK (the mold analysis
 * requires finite inputs). A stream that delivers anything else is corrupt
 * and cannot be resynchronized, so the hub drops the connection.
 */
bool hub_sample_valid(const sample_t *s);

/* What the sequence number of a sample says about its stream. */
typedef enum {
    HUB_SEQ_FIRST,      /* first sample of the stream since the hub started: a baseline only */
    HUB_SEQ_OK,         /* the next number in order (also across the 32-bit wrap) */
    HUB_SEQ_GAP,        /* numbers were skipped: `lost` samples never arrived */
    HUB_SEQ_RESET,      /* back to 0: the reader process restarted */
    HUB_SEQ_BACKWARDS   /* went back to a nonzero number or repeated: unexpected */
} hub_seq_kind_t;

typedef struct {
    hub_seq_kind_t kind;
    uint32_t       prev;  /* previous sequence number (not set for HUB_SEQ_FIRST) */
    uint32_t       seq;   /* this sample's sequence number */
    uint32_t       lost;  /* samples skipped, for HUB_SEQ_GAP */
} hub_seq_event_t;

/* Everything hub_state_on_sample() worked out about one sample. */
typedef struct {
    int             sensor;     /* slot of the sample's sensor */
    hub_seq_event_t seq;
    bool            recovered;  /* the sensor was stale and this OK sample made it fresh */
    bool            pair_ready; /* this sample completed a humidity + air temperature pair */
    bool            pair_air_ok;       /* both samples of the pair were SAMPLE_OK */
    double          pair_rh_pct;       /* the pair's humidity (meaningful if pair_air_ok) */
    double          pair_air_temp_c;   /* the pair's air temperature (meaningful if pair_air_ok) */
} hub_event_t;

/* Per-sensor bookkeeping. Read-only for callers (used in the heartbeat). */
typedef struct {
    uint64_t ok;            /* samples with status SAMPLE_OK */
    uint64_t err;           /* samples with any other status */
    bool     have_seen;     /* any sample received */
    int64_t  last_seen_ns;  /* receive time of the latest sample, any status */
    bool     have_ok;       /* an OK sample received */
    int64_t  last_ok_ns;    /* receive time of the latest OK sample */
    bool     stale;         /* stale was reported and no OK sample has come since */
    uint8_t  latest_status; /* the latest sample, kept for the surface check */
    float    latest_value;
} hub_sensor_t;

typedef struct {
    bool     have_seq;
    uint32_t last_seq;
} hub_stream_t;

/* Read-only for callers except through the functions below. */
typedef struct {
    int64_t      stale_ns;
    int64_t      start_ns;
    hub_sensor_t sensor[HUB_SENSORS];
    hub_stream_t stream[HUB_STREAMS];

    bool         have_pending_rh;   /* a humidity sample waiting for its air temperature */
    uint32_t     pending_seq;
    uint8_t      pending_status;
    float        pending_value;

    bool         have_update;
    int64_t      last_update_ns;

    uint64_t     gaps;       /* number of HUB_SEQ_GAP events */
    uint64_t     lost;       /* samples lost in those gaps, in total */
    uint64_t     resets;     /* HUB_SEQ_RESET events */
    uint64_t     backwards;  /* HUB_SEQ_BACKWARDS events */
    uint64_t     pairs;      /* completed humidity + air temperature pairs */
    uint64_t     unpaired;   /* Si7021 samples that never completed a pair */
} hub_state_t;

/*
 * `stale_s` is --stale, in seconds. `now_ns` is the hub's start time: a
 * sensor that never sends an OK sample is stale `stale_s` after it.
 */
void hub_state_init(hub_state_t *h, double stale_s, int64_t now_ns);

/*
 * Take in one sample received at `now_ns`: count it, check its sequence
 * number, pair it, and note whether it brought a stale sensor back. Returns
 * 0 and fills `ev`, or -1 (and changes nothing) if hub_sample_valid() is
 * false. A humidity sample waits for the air temperature sample that follows
 * it (sequence number one higher); a sample that cannot be paired is counted
 * in `unpaired`.
 */
int hub_state_on_sample(hub_state_t *h, const sample_t *s, int64_t now_ns,
                        hub_event_t *ev);

/*
 * Call regularly. A sensor with no OK sample for `stale_s` seconds (or, if it
 * never had one, since the start) becomes stale, once. Writes the slots of
 * the sensors that just became stale to `newly_stale` and returns how many.
 */
int hub_state_tick(hub_state_t *h, int64_t now_ns, int newly_stale[HUB_SENSORS]);

/*
 * True and `*temp_c` set if the surface temperature can be used: the latest
 * DS18B20 sample is SAMPLE_OK and is younger than `stale_s` seconds. If the
 * latest sample is an error there is no surface, even if the one before it
 * was fine.
 */
bool hub_state_surface(const hub_state_t *h, int64_t now_ns, double *temp_c);

/* Seconds since the last hub_state_mark_update(), or 0 if there was none. */
double hub_state_dt(const hub_state_t *h, int64_t now_ns);

/* Record a successful mold_update() at `now_ns`. */
void hub_state_mark_update(hub_state_t *h, int64_t now_ns);

/*
 * Pick the "VmRSS: <n> kB" line out of the text of /proc/self/status and
 * return n (kilobytes), or -1 if it is missing or malformed.
 */
long hub_parse_vmrss_kb(const char *status_text);

#endif /* HUB_STATE_H */
