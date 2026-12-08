#include "hub_state.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define NS_PER_S 1000000000LL

int hub_sensor_index(uint8_t sensor)
{
    switch (sensor) {
    case SENSOR_SI7021_HUMIDITY:
        return HUB_SENSOR_RH;
    case SENSOR_SI7021_TEMP:
        return HUB_SENSOR_AIR_TEMP;
    case SENSOR_DS18B20_TEMP:
        return HUB_SENSOR_SURFACE;
    default:
        return -1;
    }
}

const char *hub_sensor_name(int index)
{
    switch (index) {
    case HUB_SENSOR_RH:
        return "si7021_rh";
    case HUB_SENSOR_AIR_TEMP:
        return "si7021_temp";
    case HUB_SENSOR_SURFACE:
        return "ds18b20";
    default:
        return "unknown";
    }
}

int hub_stream_of(int sensor_index)
{
    if (sensor_index == HUB_SENSOR_SURFACE) {
        return HUB_STREAM_DS18B20;
    }
    return HUB_STREAM_SI7021;
}

const char *hub_stream_name(int stream)
{
    if (stream == HUB_STREAM_DS18B20) {
        return "ds18b20";
    }
    return "si7021";
}

bool hub_sample_valid(const sample_t *s)
{
    if (s == NULL) {
        return false;
    }
    if (hub_sensor_index(s->sensor) < 0) {
        return false;
    }
    if (s->status != SAMPLE_OK && s->status != SAMPLE_ERR_READ &&
        s->status != SAMPLE_ERR_TIMEOUT) {
        return false;
    }
    for (size_t i = 0; i < sizeof s->reserved; i++) {
        if (s->reserved[i] != 0) {
            return false;
        }
    }
    if (s->status == SAMPLE_OK && !isfinite(s->value)) {
        return false;
    }
    return true;
}

void hub_state_init(hub_state_t *h, double stale_s, int64_t now_ns)
{
    memset(h, 0, sizeof *h);
    h->stale_ns = (int64_t)(stale_s * (double)NS_PER_S);
    h->start_ns = now_ns;
}

/* Compare `seq` with the stream's previous number and remember it. */
static hub_seq_event_t check_seq(hub_stream_t *st, uint32_t seq)
{
    hub_seq_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = HUB_SEQ_FIRST;
    e.seq = seq;

    if (!st->have_seq) {
        st->have_seq = true;
        st->last_seq = seq;
        return e;
    }

    e.prev = st->last_seq;
    uint32_t expected = st->last_seq + 1u;  /* wraps to 0 at 0xFFFFFFFF, which is fine */
    if (seq == expected) {
        e.kind = HUB_SEQ_OK;
    } else if (seq == 0) {
        e.kind = HUB_SEQ_RESET;
    } else {
        uint32_t ahead = seq - expected;
        if (ahead < 0x80000000u) {
            e.kind = HUB_SEQ_GAP;
            e.lost = ahead;
        } else {
            e.kind = HUB_SEQ_BACKWARDS;
        }
    }
    st->last_seq = seq;
    return e;
}

int hub_state_on_sample(hub_state_t *h, const sample_t *s, int64_t now_ns,
                        hub_event_t *ev)
{
    if (!hub_sample_valid(s)) {
        return -1;
    }

    int idx = hub_sensor_index(s->sensor);
    hub_sensor_t *sensor = &h->sensor[idx];

    memset(ev, 0, sizeof *ev);
    ev->sensor = idx;

    /* Sequence check, per stream. */
    ev->seq = check_seq(&h->stream[hub_stream_of(idx)], s->seq);
    if (ev->seq.kind == HUB_SEQ_GAP) {
        h->gaps++;
        h->lost += ev->seq.lost;
    } else if (ev->seq.kind == HUB_SEQ_RESET) {
        h->resets++;
    } else if (ev->seq.kind == HUB_SEQ_BACKWARDS) {
        h->backwards++;
    }

    /* Per-sensor counts and freshness. */
    sensor->have_seen = true;
    sensor->last_seen_ns = now_ns;
    sensor->latest_status = s->status;
    sensor->latest_value = s->value;
    if (s->status == SAMPLE_OK) {
        sensor->ok++;
        sensor->have_ok = true;
        sensor->last_ok_ns = now_ns;
        if (sensor->stale) {
            sensor->stale = false;
            ev->recovered = true;
        }
    } else {
        sensor->err++;
    }

    /* Pair a humidity sample with the air temperature sample after it. */
    if (idx == HUB_SENSOR_RH) {
        if (h->have_pending_rh) {
            h->unpaired++;  /* the earlier humidity never got its temperature */
        }
        h->have_pending_rh = true;
        h->pending_seq = s->seq;
        h->pending_status = s->status;
        h->pending_value = s->value;
    } else if (idx == HUB_SENSOR_AIR_TEMP) {
        if (h->have_pending_rh && h->pending_seq + 1u == s->seq) {
            ev->pair_ready = true;
            ev->pair_air_ok = h->pending_status == SAMPLE_OK && s->status == SAMPLE_OK;
            ev->pair_rh_pct = (double)h->pending_value;
            ev->pair_air_temp_c = (double)s->value;
            h->pairs++;
        } else {
            if (h->have_pending_rh) {
                h->unpaired++;  /* the waiting humidity is not this sample's partner */
            }
            h->unpaired++;      /* this temperature has no humidity */
        }
        h->have_pending_rh = false;
    }
    return 0;
}

int hub_state_tick(hub_state_t *h, int64_t now_ns, int newly_stale[HUB_SENSORS])
{
    int count = 0;
    for (int i = 0; i < HUB_SENSORS; i++) {
        hub_sensor_t *sensor = &h->sensor[i];
        if (sensor->stale) {
            continue;
        }
        int64_t since = h->start_ns;
        if (sensor->have_ok) {
            since = sensor->last_ok_ns;
        }
        if (now_ns - since >= h->stale_ns) {
            sensor->stale = true;
            newly_stale[count] = i;
            count++;
        }
    }
    return count;
}

bool hub_state_surface(const hub_state_t *h, int64_t now_ns, double *temp_c)
{
    const hub_sensor_t *sensor = &h->sensor[HUB_SENSOR_SURFACE];
    if (!sensor->have_seen || sensor->latest_status != SAMPLE_OK) {
        return false;
    }
    if (now_ns - sensor->last_seen_ns >= h->stale_ns) {
        return false;
    }
    *temp_c = (double)sensor->latest_value;
    return true;
}

double hub_state_dt(const hub_state_t *h, int64_t now_ns)
{
    if (!h->have_update) {
        return 0.0;
    }
    return (double)(now_ns - h->last_update_ns) / (double)NS_PER_S;
}

void hub_state_mark_update(hub_state_t *h, int64_t now_ns)
{
    h->have_update = true;
    h->last_update_ns = now_ns;
}

long hub_parse_vmrss_kb(const char *status_text)
{
    if (status_text == NULL) {
        return -1;
    }
    const char *p = status_text;
    while (true) {
        const char *hit = strstr(p, "VmRSS:");
        if (hit == NULL) {
            return -1;
        }
        if (hit == status_text || hit[-1] == '\n') {
            long kb;
            if (sscanf(hit + strlen("VmRSS:"), " %ld", &kb) == 1 && kb >= 0) {
                return kb;
            }
            return -1;
        }
        p = hit + 1;
    }
}
