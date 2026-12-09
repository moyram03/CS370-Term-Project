CC     = gcc
CFLAGS = -std=c17 -Wall -Wextra -Werror
BUILD  = build
ASAN   = $(BUILD)/asan

# macOS hides mkdtemp() when _XOPEN_SOURCE is set; this brings it back.
# Linux and Pi builds are unchanged.
ifeq ($(shell uname -s),Darwin)
CFLAGS += -D_DARWIN_C_SOURCE
endif

APPLOG_SRC = tests/test_applog.c src/store/applog.c
APPLOG_DEP = src/store/applog.h src/common/sample.h
MOLD_SRC   = tests/test_mold.c src/analysis/mold.c
MOLD_DEP   = src/analysis/mold.h
SENSORS_SRC = tests/test_sensors.c src/sensors/ds18b20.c src/sensors/si7021.c
SENSORS_DEP = src/sensors/ds18b20.h src/sensors/si7021.h src/common/sample.h
IPC_SRC    = tests/test_ipc.c src/common/ipc.c src/common/logtime.c
IPC_DEP    = src/common/ipc.h src/common/logtime.h src/common/sample.h
HUB_TEST_SRC = tests/test_hub.c src/hub/hub_state.c src/analysis/mold.c
HUB_TEST_DEP = src/hub/hub_state.h src/analysis/mold.h src/common/sample.h
HUB_SRC    = src/hub/hub.c src/hub/hub_state.c src/store/applog.c src/analysis/mold.c \
             src/common/ipc.c src/common/logtime.c
HUB_DEP    = src/hub/hub_state.h src/store/applog.h src/analysis/mold.h \
             src/common/ipc.h src/common/logtime.h src/common/sample.h
# The hub reports the commit it was built from; rebuilt every time (see FORCE)
# so the hash cannot go stale. "-dirty" means uncommitted changes to tracked files.
HUB_COMMIT := $(shell git describe --always --dirty 2>/dev/null)
ifeq ($(HUB_COMMIT),)
HUB_COMMIT := unknown
endif
SUP_TEST_SRC = tests/test_supervisor.c src/supervisor/policy.c
SUP_TEST_DEP = src/supervisor/policy.h
SUP_SRC    = src/supervisor/supervisor.c src/supervisor/policy.c src/hub/hub_state.c \
             src/common/ipc.c src/common/logtime.c
SUP_DEP    = src/supervisor/policy.h src/hub/hub_state.h src/common/ipc.h \
             src/common/logtime.h src/common/sample.h
READER_SRC  = src/sensors/ds18b20_reader.c src/sensors/ds18b20.c src/common/ipc.c src/common/logtime.c
READER_DEP  = src/sensors/ds18b20.h src/common/ipc.h src/common/logtime.h src/common/sample.h
SI_READER_SRC = src/sensors/si7021_reader.c src/sensors/si7021_i2c.c src/sensors/si7021.c \
                src/common/ipc.c src/common/logtime.c
SI_READER_DEP = src/sensors/si7021.h src/sensors/si7021_i2c.h src/common/ipc.h \
                src/common/logtime.h src/common/sample.h
MOLDDET_SRC = src/app/molddet.c src/store/applog.c src/analysis/mold.c \
              src/sensors/ds18b20.c src/sensors/si7021.c src/sensors/si7021_i2c.c
MOLDDET_DEP = src/store/applog.h src/analysis/mold.h src/sensors/ds18b20.h \
              src/sensors/si7021.h src/sensors/si7021_i2c.h src/common/sample.h
BSTATS_SRC = tests/test_bench_stats.c bench/bench_stats.c
BSTATS_DEP = bench/bench_stats.h
BENCH_SRC  = bench/bench_applog.c bench/bench_stats.c src/store/applog.c
BENCH_DEP  = bench/bench_stats.h src/store/applog.h src/common/sample.h

.PHONY: all test asan clean FORCE

all: $(BUILD)/test_applog $(BUILD)/test_mold $(BUILD)/test_sensors $(BUILD)/test_ipc \
    $(BUILD)/test_hub $(BUILD)/test_supervisor $(BUILD)/ds18b20_reader $(BUILD)/hub \
    $(BUILD)/supervisor
all: $(BUILD)/test_bench_stats $(BUILD)/bench_applog

# Storage benchmark (not part of `make test`). Pass options with
# BENCH_ARGS, e.g. make bench BENCH_ARGS="--quick".
.PHONY: bench
bench: $(BUILD)/bench_applog
	./$(BUILD)/bench_applog $(BENCH_ARGS)

# Build and run all tests. All always run, so a failure in one does not
# hide the others; the target fails if any failed.
test: $(BUILD)/test_applog $(BUILD)/test_mold $(BUILD)/test_sensors $(BUILD)/test_ipc \
    $(BUILD)/test_hub $(BUILD)/test_supervisor $(BUILD)/test_bench_stats
	@status=0; \
	./$(BUILD)/test_applog || status=1; \
	./$(BUILD)/test_mold || status=1; \
	./$(BUILD)/test_sensors || status=1; \
	./$(BUILD)/test_ipc || status=1; \
	./$(BUILD)/test_hub || status=1; \
	./$(BUILD)/test_supervisor || status=1; \
	./$(BUILD)/test_bench_stats || status=1; \
	exit $$status

# Build all tests with AddressSanitizer and UBSan, then run them.
asan: $(ASAN)/test_applog $(ASAN)/test_mold $(ASAN)/test_sensors $(ASAN)/test_ipc \
    $(ASAN)/test_hub $(ASAN)/test_supervisor $(ASAN)/test_bench_stats
	@status=0; \
	./$(ASAN)/test_applog || status=1; \
	./$(ASAN)/test_mold || status=1; \
	./$(ASAN)/test_sensors || status=1; \
	./$(ASAN)/test_ipc || status=1; \
	./$(ASAN)/test_hub || status=1; \
	./$(ASAN)/test_supervisor || status=1; \
	./$(ASAN)/test_bench_stats || status=1; \
	exit $$status

$(BUILD)/test_applog: $(APPLOG_SRC) $(APPLOG_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

$(BUILD)/test_mold: $(MOLD_SRC) $(MOLD_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) -lm

$(BUILD)/test_sensors: $(SENSORS_SRC) $(SENSORS_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

$(BUILD)/test_ipc: $(IPC_SRC) $(IPC_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

$(BUILD)/test_hub: $(HUB_TEST_SRC) $(HUB_TEST_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) -lm

$(BUILD)/test_supervisor: $(SUP_TEST_SRC) $(SUP_TEST_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) -lm

# Unit test for the storage benchmark's statistics helper.
$(BUILD)/test_bench_stats: $(BSTATS_SRC) $(BSTATS_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

# The storage benchmark. Same CFLAGS as the hub, so timings match the real build.
$(BUILD)/bench_applog: $(BENCH_SRC) $(BENCH_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

# The supervisor process. It reuses the hub's tested /proc parser, so it
# links hub_state.c (and needs -lm for it).
$(BUILD)/supervisor: $(SUP_SRC) $(SUP_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) -lm

# The hub process.
$(BUILD)/hub: $(HUB_SRC) $(HUB_DEP) FORCE | $(BUILD)
	$(CC) $(CFLAGS) -DHUB_COMMIT=\"$(HUB_COMMIT)\" -o $@ $(filter %.c,$^) -lm

FORCE:

# The DS18B20 sensor process.
$(BUILD)/ds18b20_reader: $(READER_SRC) $(READER_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

# The Si7021 sensor process. It uses Linux i2c-dev, so it is only part of
# `all` on Linux.
$(BUILD)/si7021_reader: $(SI_READER_SRC) $(SI_READER_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

# The single-process mold detector. Linux only, like the Si7021 reader.
$(BUILD)/molddet: $(MOLDDET_SRC) $(MOLDDET_DEP) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) -lm

ifeq ($(shell uname -s),Linux)
all: $(BUILD)/si7021_reader $(BUILD)/molddet
endif

$(ASAN)/test_applog: $(APPLOG_SRC) $(APPLOG_DEP) | $(ASAN)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -g -o $@ $(filter %.c,$^)

$(ASAN)/test_mold: $(MOLD_SRC) $(MOLD_DEP) | $(ASAN)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -g -o $@ $(filter %.c,$^) -lm

$(ASAN)/test_sensors: $(SENSORS_SRC) $(SENSORS_DEP) | $(ASAN)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -g -o $@ $(filter %.c,$^)

$(ASAN)/test_ipc: $(IPC_SRC) $(IPC_DEP) | $(ASAN)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -g -o $@ $(filter %.c,$^)

$(ASAN)/test_hub: $(HUB_TEST_SRC) $(HUB_TEST_DEP) | $(ASAN)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -g -o $@ $(filter %.c,$^) -lm

$(ASAN)/test_supervisor: $(SUP_TEST_SRC) $(SUP_TEST_DEP) | $(ASAN)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -g -o $@ $(filter %.c,$^) -lm

$(ASAN)/test_bench_stats: $(BSTATS_SRC) $(BSTATS_DEP) | $(ASAN)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -g -o $@ $(filter %.c,$^)

$(BUILD) $(ASAN):
	mkdir -p $@

clean:
	rm -rf $(BUILD)
