#include "../src/hub/hub_state.h"
#include "../src/analysis/mold.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/*
 * Tests for the hub's decisions (hub_state): validating samples, counting
 * lost samples and spotting reader restarts, pairing humidity with air
 * temperature, staleness and recovery, and whether the surface reading can
 * be used. Time is a plain number passed in, so nothing waits. CHECK()
 * reports a failure and keeps going, so one run shows every problem. Exit
 * status is 0 only if every check passed.
 */

static int failures;
static int checks;

#define CHECK(cond)                                                       \
    do {                                                                  \
        checks++;                                                         \
        if (!(cond)) {                                                    \
            fprintf(stderr, "  %s:%d: CHECK failed: %s\n",                \
                    __FILE__, __LINE__, #cond);                           \
            failures++;                                                   \
        }                                                                 \
    } while (0)

/* True if `a` is within `tol` of `b`. */
static int near(double a, double b, double tol)
{
    return fabs(a - b) <= tol;
}

#define NEAR(a, b, tol) CHECK(near((a), (b), (tol)))

#define SEC(n) ((int64_t)(n) * 1000000000LL)

static sample_t make_sample(uint8_t sensor, uint32_t seq, uint8_t status, float value)
{
    sample_t s;
    memset(&s, 0, sizeof s);
    s.timestamp_ms = 1700000000000LL;
    s.seq = seq;
    s.value = value;
    s.sensor = sensor;
    s.status = status;
    return s;
}

/* Feed one sample; checks that it was accepted. */
static hub_event_t feed(hub_state_t *h, uint8_t sensor, uint32_t seq,
                        uint8_t status, float value, int64_t now_ns)
{
    sample_t s = make_sample(sensor, seq, status, value);
    hub_event_t ev;
    memset(&ev, 0, sizeof ev);
    CHECK(hub_state_on_sample(h, &s, now_ns, &ev) == 0);
    return ev;
}

#define RH   SENSOR_SI7021_HUMIDITY
#define AIR  SENSOR_SI7021_TEMP
#define SURF SENSOR_DS18B20_TEMP

static void test_valid(void)
{
    sample_t s = make_sample(RH, 0, SAMPLE_OK, 50.0f);
    CHECK(hub_sample_valid(&s));
    s = make_sample(AIR, 0, SAMPLE_ERR_READ, 0.0f);
    CHECK(hub_sample_valid(&s));
    s = make_sample(SURF, 0, SAMPLE_ERR_TIMEOUT, 0.0f);
    CHECK(hub_sample_valid(&s));

    s = make_sample(0, 0, SAMPLE_OK, 1.0f);
    CHECK(!hub_sample_valid(&s));
    s = make_sample(4, 0, SAMPLE_OK, 1.0f);
    CHECK(!hub_sample_valid(&s));
    s = make_sample(255, 0, SAMPLE_OK, 1.0f);
    CHECK(!hub_sample_valid(&s));
    s = make_sample(RH, 0, 3, 1.0f);
    CHECK(!hub_sample_valid(&s));
    s = make_sample(RH, 0, 255, 1.0f);
    CHECK(!hub_sample_valid(&s));

    s = make_sample(RH, 0, SAMPLE_OK, 1.0f);
    s.reserved[5] = 1;
    CHECK(!hub_sample_valid(&s));

    /* The mold analysis needs finite inputs, so an OK sample must have one. */
    s = make_sample(RH, 0, SAMPLE_OK, NAN);
    CHECK(!hub_sample_valid(&s));
    s = make_sample(RH, 0, SAMPLE_OK, INFINITY);
    CHECK(!hub_sample_valid(&s));
    s = make_sample(RH, 0, SAMPLE_ERR_READ, NAN);  /* an error's value is ignored */
    CHECK(hub_sample_valid(&s));

    CHECK(!hub_sample_valid(NULL));

    /* An invalid sample is refused and changes nothing. */
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);
    hub_event_t ev;
    s = make_sample(7, 0, SAMPLE_OK, 1.0f);
    CHECK(hub_state_on_sample(&h, &s, SEC(1), &ev) == -1);
    CHECK(!h.stream[HUB_STREAM_SI7021].have_seq);
    CHECK(h.sensor[HUB_SENSOR_RH].ok == 0);
}

static void test_names(void)
{
    CHECK(hub_sensor_index(RH) == HUB_SENSOR_RH);
    CHECK(hub_sensor_index(AIR) == HUB_SENSOR_AIR_TEMP);
    CHECK(hub_sensor_index(SURF) == HUB_SENSOR_SURFACE);
    CHECK(hub_sensor_index(0) == -1);
    CHECK(strcmp(hub_sensor_name(HUB_SENSOR_SURFACE), "ds18b20") == 0);
    CHECK(strcmp(hub_sensor_name(HUB_SENSOR_RH), "si7021_rh") == 0);
    CHECK(hub_stream_of(HUB_SENSOR_RH) == HUB_STREAM_SI7021);
    CHECK(hub_stream_of(HUB_SENSOR_AIR_TEMP) == HUB_STREAM_SI7021);
    CHECK(hub_stream_of(HUB_SENSOR_SURFACE) == HUB_STREAM_DS18B20);
}

static void test_pairing(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);
    hub_event_t ev;

    /* Humidity then the air temperature right after it makes a pair. */
    ev = feed(&h, RH, 0, SAMPLE_OK, 55.5f, SEC(1));
    CHECK(!ev.pair_ready);
    ev = feed(&h, AIR, 1, SAMPLE_OK, 23.25f, SEC(1));
    CHECK(ev.pair_ready);
    CHECK(ev.pair_air_ok);
    NEAR(ev.pair_rh_pct, 55.5, 1e-6);
    NEAR(ev.pair_air_temp_c, 23.25, 1e-6);
    CHECK(h.pairs == 1);
    CHECK(h.unpaired == 0);

    /* A surface sample never makes a pair. */
    ev = feed(&h, SURF, 0, SAMPLE_OK, 20.0f, SEC(2));
    CHECK(!ev.pair_ready);

    /* An air temperature with no humidity before it. */
    ev = feed(&h, AIR, 3, SAMPLE_OK, 23.0f, SEC(3));
    CHECK(!ev.pair_ready);
    CHECK(h.unpaired == 1);

    /* A second humidity replaces one still waiting; the lost one is counted. */
    ev = feed(&h, RH, 4, SAMPLE_OK, 50.0f, SEC(4));
    ev = feed(&h, RH, 6, SAMPLE_OK, 51.0f, SEC(5));
    CHECK(!ev.pair_ready);
    CHECK(h.unpaired == 2);
    ev = feed(&h, AIR, 7, SAMPLE_OK, 22.0f, SEC(5));
    CHECK(ev.pair_ready);
    NEAR(ev.pair_rh_pct, 51.0, 1e-6);  /* the newer humidity */
    CHECK(h.pairs == 2);

    /* Sequence numbers that are not next to each other do not pair. */
    ev = feed(&h, RH, 10, SAMPLE_OK, 50.0f, SEC(6));
    ev = feed(&h, AIR, 12, SAMPLE_OK, 22.0f, SEC(6));
    CHECK(!ev.pair_ready);
    CHECK(h.unpaired == 4);  /* the waiting humidity and this temperature */
    CHECK(h.pairs == 2);
}

static void test_pairing_errors_and_wrap(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);
    hub_event_t ev;

    /* A pair where the reader failed is still a pair, but not usable air. */
    feed(&h, RH, 0, SAMPLE_ERR_READ, 0.0f, SEC(1));
    ev = feed(&h, AIR, 1, SAMPLE_ERR_READ, 0.0f, SEC(1));
    CHECK(ev.pair_ready);
    CHECK(!ev.pair_air_ok);

    /* One OK and one error is not usable either. */
    feed(&h, RH, 2, SAMPLE_OK, 50.0f, SEC(2));
    ev = feed(&h, AIR, 3, SAMPLE_ERR_TIMEOUT, 0.0f, SEC(2));
    CHECK(ev.pair_ready);
    CHECK(!ev.pair_air_ok);
    feed(&h, RH, 4, SAMPLE_ERR_READ, 0.0f, SEC(3));
    ev = feed(&h, AIR, 5, SAMPLE_OK, 20.0f, SEC(3));
    CHECK(ev.pair_ready);
    CHECK(!ev.pair_air_ok);

    /* Pairing works across the 32-bit wrap of the sequence number. */
    hub_state_t w;
    hub_state_init(&w, 90.0, 0);
    feed(&w, RH, 0xFFFFFFFEu, SAMPLE_OK, 50.0f, SEC(1));
    feed(&w, AIR, 0xFFFFFFFFu, SAMPLE_OK, 20.0f, SEC(1));
    feed(&w, RH, 0, SAMPLE_OK, 51.0f, SEC(2));
    ev = feed(&w, AIR, 1, SAMPLE_OK, 21.0f, SEC(2));
    CHECK(ev.pair_ready);
    CHECK(w.pairs == 2);
    CHECK(w.resets == 0);
    CHECK(w.gaps == 0);
}

static void test_gaps(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);
    hub_event_t ev;

    /* The first sample of a stream is only a baseline, even if not 0. */
    ev = feed(&h, SURF, 7, SAMPLE_OK, 20.0f, SEC(1));
    CHECK(ev.seq.kind == HUB_SEQ_FIRST);
    ev = feed(&h, SURF, 8, SAMPLE_OK, 20.0f, SEC(2));
    CHECK(ev.seq.kind == HUB_SEQ_OK);
    CHECK(h.gaps == 0);

    /* Seq 9 and 10 never arrived. */
    ev = feed(&h, SURF, 11, SAMPLE_OK, 20.0f, SEC(3));
    CHECK(ev.seq.kind == HUB_SEQ_GAP);
    CHECK(ev.seq.lost == 2);
    CHECK(ev.seq.prev == 8);
    CHECK(ev.seq.seq == 11);
    CHECK(h.gaps == 1);
    CHECK(h.lost == 2);

    /* Counts accumulate. */
    feed(&h, SURF, 12, SAMPLE_OK, 20.0f, SEC(4));
    ev = feed(&h, SURF, 16, SAMPLE_OK, 20.0f, SEC(5));
    CHECK(ev.seq.kind == HUB_SEQ_GAP);
    CHECK(ev.seq.lost == 3);
    CHECK(h.gaps == 2);
    CHECK(h.lost == 5);

    /* Failed readings count in the sequence like any other. */
    ev = feed(&h, SURF, 17, SAMPLE_ERR_READ, 0.0f, SEC(6));
    CHECK(ev.seq.kind == HUB_SEQ_OK);
}

static void test_streams(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);
    hub_event_t ev;

    /* The Si7021 reader numbers both its samples from one counter, so
     * humidity and air temperature are one stream: no gaps here. */
    ev = feed(&h, RH, 0, SAMPLE_OK, 50.0f, SEC(1));
    CHECK(ev.seq.kind == HUB_SEQ_FIRST);
    ev = feed(&h, AIR, 1, SAMPLE_OK, 20.0f, SEC(1));
    CHECK(ev.seq.kind == HUB_SEQ_OK);
    ev = feed(&h, RH, 2, SAMPLE_OK, 50.0f, SEC(2));
    CHECK(ev.seq.kind == HUB_SEQ_OK);
    ev = feed(&h, AIR, 3, SAMPLE_OK, 20.0f, SEC(2));
    CHECK(ev.seq.kind == HUB_SEQ_OK);
    CHECK(h.gaps == 0);

    /* The DS18B20 has its own counter: its own baseline, and its own gaps. */
    ev = feed(&h, SURF, 0, SAMPLE_OK, 20.0f, SEC(2));
    CHECK(ev.seq.kind == HUB_SEQ_FIRST);
    ev = feed(&h, SURF, 1, SAMPLE_OK, 20.0f, SEC(3));
    CHECK(ev.seq.kind == HUB_SEQ_OK);

    /* Losing the Si7021 pair at seq 4 and 5 is one gap of 2. */
    ev = feed(&h, RH, 6, SAMPLE_OK, 50.0f, SEC(4));
    CHECK(ev.seq.kind == HUB_SEQ_GAP);
    CHECK(ev.seq.lost == 2);
    CHECK(h.gaps == 1);
    ev = feed(&h, SURF, 2, SAMPLE_OK, 20.0f, SEC(4));
    CHECK(ev.seq.kind == HUB_SEQ_OK);  /* unaffected */
}

static void test_reset(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);
    hub_event_t ev;

    feed(&h, SURF, 10, SAMPLE_OK, 20.0f, SEC(1));
    feed(&h, SURF, 11, SAMPLE_OK, 20.0f, SEC(2));
    ev = feed(&h, SURF, 0, SAMPLE_OK, 20.0f, SEC(3));
    CHECK(ev.seq.kind == HUB_SEQ_RESET);
    CHECK(ev.seq.prev == 11);
    CHECK(h.resets == 1);
    CHECK(h.gaps == 0);

    /* The new count carries on from 0. */
    ev = feed(&h, SURF, 1, SAMPLE_OK, 20.0f, SEC(4));
    CHECK(ev.seq.kind == HUB_SEQ_OK);

    /* Going back to a nonzero number, or repeating one, is not a restart. */
    feed(&h, SURF, 20, SAMPLE_OK, 20.0f, SEC(5));
    ev = feed(&h, SURF, 17, SAMPLE_OK, 20.0f, SEC(6));
    CHECK(ev.seq.kind == HUB_SEQ_BACKWARDS);
    CHECK(h.backwards == 1);
    ev = feed(&h, SURF, 18, SAMPLE_OK, 20.0f, SEC(7));
    CHECK(ev.seq.kind == HUB_SEQ_OK);  /* the new baseline is 17 */
    ev = feed(&h, SURF, 18, SAMPLE_OK, 20.0f, SEC(8));
    CHECK(ev.seq.kind == HUB_SEQ_BACKWARDS);  /* a repeat */
    CHECK(h.backwards == 2);
    CHECK(h.resets == 1);

    /* The wrap from 0xFFFFFFFF to 0 is normal counting, not a restart. */
    hub_state_t w;
    hub_state_init(&w, 90.0, 0);
    feed(&w, SURF, 0xFFFFFFFEu, SAMPLE_OK, 20.0f, SEC(1));
    ev = feed(&w, SURF, 0xFFFFFFFFu, SAMPLE_OK, 20.0f, SEC(2));
    CHECK(ev.seq.kind == HUB_SEQ_OK);
    ev = feed(&w, SURF, 0, SAMPLE_OK, 20.0f, SEC(3));
    CHECK(ev.seq.kind == HUB_SEQ_OK);
    CHECK(w.resets == 0);
}

/* Sensors that all have fresh OK samples at time `t`. */
static void feed_all_fresh(hub_state_t *h, int64_t t, uint32_t si_seq, uint32_t ds_seq)
{
    feed(h, RH, si_seq, SAMPLE_OK, 50.0f, t);
    feed(h, AIR, si_seq + 1, SAMPLE_OK, 20.0f, t);
    feed(h, SURF, ds_seq, SAMPLE_OK, 20.0f, t);
}

static void test_stale_and_recovery(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);
    hub_event_t ev;
    int newly[HUB_SENSORS];

    feed(&h, SURF, 0, SAMPLE_OK, 20.0f, SEC(0));
    feed(&h, RH, 0, SAMPLE_OK, 50.0f, SEC(80));
    feed(&h, AIR, 1, SAMPLE_OK, 20.0f, SEC(80));

    CHECK(hub_state_tick(&h, SEC(89), newly) == 0);
    /* Exactly --stale seconds with no OK sample is stale. Only the DS18B20
     * is: the Si7021 sensors reported 10 s ago. */
    CHECK(hub_state_tick(&h, SEC(90), newly) == 1);
    CHECK(newly[0] == HUB_SENSOR_SURFACE);
    CHECK(h.sensor[HUB_SENSOR_SURFACE].stale);
    /* Reported once only. */
    CHECK(hub_state_tick(&h, SEC(91), newly) == 0);
    CHECK(hub_state_tick(&h, SEC(100), newly) == 0);

    /* Error samples do not bring it back. */
    ev = feed(&h, SURF, 1, SAMPLE_ERR_READ, 0.0f, SEC(100));
    CHECK(!ev.recovered);
    CHECK(h.sensor[HUB_SENSOR_SURFACE].stale);

    /* The first OK sample does, once. */
    ev = feed(&h, SURF, 2, SAMPLE_OK, 20.0f, SEC(110));
    CHECK(ev.recovered);
    CHECK(!h.sensor[HUB_SENSOR_SURFACE].stale);
    ev = feed(&h, SURF, 3, SAMPLE_OK, 20.0f, SEC(111));
    CHECK(!ev.recovered);

    /* A new silence starts from the latest OK sample (111). At 200 s the
     * two Si7021 sensors (silent since 80) are stale, the DS18B20 (89 s
     * since 111) is not yet, and at 201 s it is. */
    CHECK(hub_state_tick(&h, SEC(200), newly) == 2);
    CHECK(newly[0] == HUB_SENSOR_RH);
    CHECK(newly[1] == HUB_SENSOR_AIR_TEMP);
    CHECK(!h.sensor[HUB_SENSOR_SURFACE].stale);
    CHECK(hub_state_tick(&h, SEC(201), newly) == 1);
    CHECK(newly[0] == HUB_SENSOR_SURFACE);
}

static void test_stale_never_seen(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, SEC(1000));  /* the hub started at t = 1000 s */
    int newly[HUB_SENSORS];

    /* A sensor that never reports is stale 90 s after the hub started. */
    CHECK(hub_state_tick(&h, SEC(1089), newly) == 0);
    CHECK(hub_state_tick(&h, SEC(1090), newly) == HUB_SENSORS);

    /* Its first OK sample is a recovery. */
    hub_event_t ev = feed(&h, SURF, 0, SAMPLE_OK, 20.0f, SEC(1095));
    CHECK(ev.recovered);

    /* A sensor that only ever sent errors stays stale, and is not counted
     * as recovered. */
    hub_state_t e;
    hub_state_init(&e, 90.0, 0);
    feed(&e, SURF, 0, SAMPLE_ERR_READ, 0.0f, SEC(10));
    CHECK(hub_state_tick(&e, SEC(90), newly) == HUB_SENSORS);
    ev = feed(&e, SURF, 1, SAMPLE_ERR_READ, 0.0f, SEC(100));
    CHECK(!ev.recovered);
}

static void test_never_stale_when_healthy(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);
    int newly[HUB_SENSORS];
    int total_stale = 0;
    uint32_t si = 0;
    uint32_t ds = 0;

    /* A reading every 30 s for 10 minutes, with a check each second. */
    for (int t = 0; t <= 600; t++) {
        if (t % 30 == 0) {
            feed_all_fresh(&h, SEC(t), si, ds);
            si += 2;
            ds += 1;
        }
        total_stale += hub_state_tick(&h, SEC(t), newly);
    }
    CHECK(total_stale == 0);
    CHECK(h.gaps == 0);
    CHECK(h.pairs == 21);
}

static void test_recovered_only_if_stale(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);
    hub_event_t ev = feed(&h, SURF, 0, SAMPLE_OK, 20.0f, SEC(1));
    CHECK(!ev.recovered);
    ev = feed(&h, SURF, 1, SAMPLE_OK, 20.0f, SEC(2));
    CHECK(!ev.recovered);
}

static void test_surface(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);
    double temp = -1.0;

    CHECK(!hub_state_surface(&h, SEC(1), &temp));  /* nothing received yet */

    feed(&h, SURF, 0, SAMPLE_OK, 22.5f, SEC(10));
    CHECK(hub_state_surface(&h, SEC(20), &temp));
    NEAR(temp, 22.5, 1e-6);
    CHECK(hub_state_surface(&h, SEC(99), &temp));   /* 89 s old */
    CHECK(!hub_state_surface(&h, SEC(100), &temp)); /* 90 s old: not younger */
    CHECK(!hub_state_surface(&h, SEC(500), &temp));

    /* An error is the latest sample, so there is no surface, even though the
     * sample before it was fine and recent. */
    feed(&h, SURF, 1, SAMPLE_OK, 22.5f, SEC(200));
    CHECK(hub_state_surface(&h, SEC(201), &temp));
    feed(&h, SURF, 2, SAMPLE_ERR_READ, 0.0f, SEC(202));
    CHECK(!hub_state_surface(&h, SEC(203), &temp));

    /* A good sample brings it back. */
    feed(&h, SURF, 3, SAMPLE_OK, 23.0f, SEC(210));
    CHECK(hub_state_surface(&h, SEC(211), &temp));
    NEAR(temp, 23.0, 1e-6);
}

/* Run the mold analysis the way the hub does, for one air reading. */
static int run_mold(mold_state_t *m, hub_state_t *h, int64_t now_ns,
                    mold_result_t *r)
{
    mold_input_t in;
    memset(&in, 0, sizeof in);
    in.have_air = true;
    in.air_temp_c = 24.0;
    in.air_rh_pct = 85.0;
    double surface = 0.0;
    in.have_surface = hub_state_surface(h, now_ns, &surface);
    in.surface_temp_c = surface;
    return mold_update(m, &in, 2.0, r);
}

static void test_stale_surface_gives_degraded(void)
{
    hub_state_t h;
    hub_state_init(&h, 6.0, 0);  /* --stale 6 */
    mold_state_t m;
    mold_init(&m);
    mold_result_t r;

    feed(&h, SURF, 0, SAMPLE_OK, 20.0f, SEC(10));

    /* A fresh surface reading: not degraded. */
    CHECK(run_mold(&m, &h, SEC(12), &r) == 0);
    CHECK(!r.degraded);

    /* The DS18B20 goes silent: past 6 s the analysis runs without it. */
    CHECK(run_mold(&m, &h, SEC(15), &r) == 0);
    CHECK(!r.degraded);   /* 5 s old */
    CHECK(run_mold(&m, &h, SEC(16), &r) == 0);
    CHECK(r.degraded);    /* 6 s old */

    /* It comes back: no longer degraded. */
    feed(&h, SURF, 1, SAMPLE_OK, 20.0f, SEC(20));
    CHECK(run_mold(&m, &h, SEC(21), &r) == 0);
    CHECK(!r.degraded);
}

static void test_dt(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);

    NEAR(hub_state_dt(&h, SEC(5)), 0.0, 1e-12);  /* nothing to measure from */
    hub_state_mark_update(&h, SEC(10));
    NEAR(hub_state_dt(&h, SEC(40)), 30.0, 1e-9);
    NEAR(hub_state_dt(&h, SEC(10)), 0.0, 1e-12);
    hub_state_mark_update(&h, SEC(40));
    NEAR(hub_state_dt(&h, SEC(45)), 5.0, 1e-9);
}

static void test_counts(void)
{
    hub_state_t h;
    hub_state_init(&h, 90.0, 0);
    feed(&h, RH, 0, SAMPLE_OK, 50.0f, SEC(1));
    feed(&h, AIR, 1, SAMPLE_ERR_READ, 0.0f, SEC(1));
    feed(&h, RH, 2, SAMPLE_OK, 50.0f, SEC(31));
    CHECK(h.sensor[HUB_SENSOR_RH].ok == 2);
    CHECK(h.sensor[HUB_SENSOR_RH].err == 0);
    CHECK(h.sensor[HUB_SENSOR_AIR_TEMP].ok == 0);
    CHECK(h.sensor[HUB_SENSOR_AIR_TEMP].err == 1);
    CHECK(h.sensor[HUB_SENSOR_RH].have_ok);
    CHECK(h.sensor[HUB_SENSOR_RH].last_ok_ns == SEC(31));
    CHECK(h.sensor[HUB_SENSOR_AIR_TEMP].have_seen);
    CHECK(!h.sensor[HUB_SENSOR_AIR_TEMP].have_ok);
    CHECK(!h.sensor[HUB_SENSOR_SURFACE].have_seen);
}

static void test_vmrss(void)
{
    const char *status =
        "Name:\thub\n"
        "VmPeak:\t   20480 kB\n"
        "VmHWM:\t    5000 kB\n"
        "VmRSS:\t    3456 kB\n"
        "RssAnon:\t    1000 kB\n";
    CHECK(hub_parse_vmrss_kb(status) == 3456);
    CHECK(hub_parse_vmrss_kb("VmRSS: 12 kB\n") == 12);   /* at the very start */
    CHECK(hub_parse_vmrss_kb("VmRSS:\t0 kB\n") == 0);
    CHECK(hub_parse_vmrss_kb("Name:\thub\nVmPeak:\t1 kB\n") == -1);
    CHECK(hub_parse_vmrss_kb("VmRSS:\tabc kB\n") == -1);
    CHECK(hub_parse_vmrss_kb("VmRSS:\n") == -1);
    CHECK(hub_parse_vmrss_kb("xVmRSS: 5 kB\n") == -1);   /* not at a line start */
    CHECK(hub_parse_vmrss_kb("") == -1);
    CHECK(hub_parse_vmrss_kb(NULL) == -1);
}

static void run(const char *name, void (*test)(void))
{
    int before = failures;
    test();
    if (failures == before) {
        printf("PASS %s\n", name);
    } else {
        printf("FAIL %s\n", name);
    }
}

#define RUN(test) run(#test, test)

int main(void)
{
    RUN(test_valid);
    RUN(test_names);
    RUN(test_pairing);
    RUN(test_pairing_errors_and_wrap);
    RUN(test_gaps);
    RUN(test_streams);
    RUN(test_reset);
    RUN(test_stale_and_recovery);
    RUN(test_stale_never_seen);
    RUN(test_never_stale_when_healthy);
    RUN(test_recovered_only_if_stale);
    RUN(test_surface);
    RUN(test_stale_surface_gives_degraded);
    RUN(test_dt);
    RUN(test_counts);
    RUN(test_vmrss);

    printf("\n%d checks, %d failed\n", checks, failures);
    if (failures == 0) {
        return 0;
    }
    return 1;
}
