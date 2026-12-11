# Prompt Log: Rishab Karki

CS370 Term Project (mold risk monitor). My part was the sensors (DS18B20 and Si7021 readers), the mold-risk analysis (`src/analysis/mold.c`), Mechanism E (IPC, hub, supervisor), and running the Pi work: wiring, the 48-hour soak, fault injection, the ice-pack test, and the Pi timing and storage measurements.

The sources are my six raw Claude Code transcripts in `process/rishab/` and the git history. Dates are local time (the same as the git commit dates; MDT in October, MST in December), with UTC in brackets. Most of my Claude Code prompts were drafted with Claude in a separate planning chat on claude.ai, which is not a Claude Code session and so is not in these transcripts; I pasted them into Claude Code, read each plan it proposed, and approved, changed or rejected it before any code was written. Prompts below are quoted from the transcripts; "…" marks text I cut.

| Transcript | Where | What it covers |
|---|---|---|
| `097187d3-3246-432a-b2fc-96c76b2b20b0.jsonl` | Mac | A one-minute session on Oct 27, no development work |
| `0db36b85-2bda-4786-9678-4d50abd31b99.jsonl` | Mac | Oct 29 to Dec 8 (one session, resumed): Episodes 1 to 6, 8, 9, 10 |
| `9749a52f-5477-4c67-883c-db78117a4ed4.jsonl` | Pi | Episode 7 (Si7021 reader plan) |
| `64764118-a533-45a4-b170-65e489c64267.jsonl` | Pi | Episode 7 (Si7021 reader on real hardware) |
| `2d7bc85c-0d07-4890-bd92-03c453181fcc.jsonl` | Pi | Episode 7 (`molddet` pipeline on real hardware) |
| `2c5e7a28-cb16-402f-bb74-aedbc1985e18.jsonl` | Pi | Copying transcripts out for Deliverable 2, no development work |

Required episode types:

| Requirement | Episode |
|---|---|
| Revised plan | 4 and 9 (also 5, 6 and 10) |
| Rejected diff | 2. See "Gaps": this was a proposed change I rejected before it was applied |
| Tool-output debugging loop with real hardware evidence | 7 and 8 (also 3) |
| Review of Moises's work | 1 (also 3 and 10) |

---

## Episode 1: Review of Moises's sample format, the missing air temperature

- **Date / transcript:** Oct 29, 2026, 17:36 [2026-10-29T23:36Z], `0db36b85-2bda-4786-9678-4d50abd31b99.jsonl`
- **My prompt:** "sample.h has no sensor ID for the Si7021’s temperature reading, but the mold analysis needs air temperature from the Si7021 to compute dew point. Add SENSOR_SI7021_TEMP = 3 to sensor_id_t, commented as air temperature in degrees C. Update the comment on SENSOR_DS18B20_TEMP to say it’s the surface temperature. Don’t change the struct layout. Update the “Data format” section of CLAUDE.md to match. Run make test and show the output. Don’t commit."
- **Claude's response:** Claude added the enum value and the comments without changing the 24-byte `sample_t`, updated the data-format section of `CLAUDE.md`, and ran `make test`.
- **My judgement:** When I read Moises's `sample.h` (marked "agreed; don't change without asking"), it only had IDs for Si7021 humidity and the DS18B20. Our detection logic computes the dew point, which needs the air temperature too, so the shared format couldn't carry what my half needed. Because it is shared, I asked Moises before changing it. Adding an enum value doesn't change the struct layout, so none of his storage code or his 206 storage checks were affected.
- **Outcome:** Commit `e8f6dda` "M3: add SENSOR_SI7021_TEMP for air temperature". The ID is used by the Si7021 reader, the hub and the stored log.

## Episode 2: Rejected change, an unverified "portable" build fix

- **Date / transcript:** Oct 29, 2026, 17:20 [2026-10-29T23:20Z], `0db36b85-2bda-4786-9678-4d50abd31b99.jsonl`
- **What happened:** `make test` failed on my Mac: `call to undeclared function 'mkdtemp'` in `tests/test_applog.c`. Claude explained that macOS hides `mkdtemp` under `-std=c17` and offered two fixes. It recommended adding `-D_POSIX_C_SOURCE=200809L` to the Makefile as "the portable choice", but said it hadn't checked that it worked on macOS.
- **My judgement:** I rejected that fix. The test file already defines `_XOPEN_SOURCE 700`, which is a POSIX mode, and in POSIX mode macOS's headers hide `mkdtemp`, so another POSIX flag could not fix it. I told Claude: "Don’t use -D_POSIX_C_SOURCE. The test already defines _XOPEN_SOURCE 700, and macOS hides mkdtemp in POSIX mode. In the Makefile only, add -D_DARWIN_C_SOURCE to CFLAGS when uname -s is Darwin, using an ifeq block, so Linux and Pi builds are unchanged. Don’t touch tests/ or src/store/. Run make clean && make test and show the output. Don’t commit." That kept the Pi build exactly as it was and didn't edit Moises's files.
- **Outcome:** The test program built on macOS. Commit `343c0dc` "M3: fix test build on macOS". (The reason `_POSIX_C_SOURCE` can't work came from my planning chat, not from my own knowledge at the time.)

## Episode 3: A storage test that only failed on macOS

- **Date / transcript:** Oct 29, 2026, 17:20 to 17:23 [2026-10-29T23:20Z], `0db36b85-2bda-4786-9678-4d50abd31b99.jsonl`; confirmed on the Pi Oct 30
- **What happened:** With the build fixed, `test_partial_write_is_removed` failed on macOS:
  ```
  tests/test_applog.c:328: CHECK failed: applog_append(log, &s) == -1
  tests/test_applog.c:329: CHECK failed: errno == EFBIG
  tests/test_applog.c:330: CHECK failed: file_size() == 3 * APPLOG_RECORD_SIZE
  tests/test_applog.c:130: CHECK failed: c.count == n
  FAIL test_partial_write_is_removed
  ```
  Claude said the test uses `RLIMIT_FSIZE` to make a write fail partway, that macOS apparently let the write succeed, and that `CLAUDE.md` says never to weaken a test, so it stopped and asked instead of editing Moises's test.
- **My judgement:** I didn't change the test, because it is Moises's and it tests the right thing. I committed the build fix with the known issue in the commit message and checked the real target: on the Pi the same test passed (`206 checks, 0 failed`). I told Moises it fails only on macOS and left the decision to him.
- **Outcome:** Known macOS-only failure, recorded in the commit body; passes on the Pi and on Linux.

## Episode 4: Revised plan, the 90% surface-humidity threshold

- **Date / transcript:** Oct 29, 2026, 17:45 [2026-10-29T23:45Z], `0db36b85-2bda-4786-9678-4d50abd31b99.jsonl`
- **My prompt:** "Plan first; wait for my approval. Write only src/analysis/mold.h. No implementation, no Makefile changes. Pure analysis: no I/O, sensor IDs, or clocks. The hub passes plain numbers in. … Constants: 80%/90% surface RH, 5–40 °C range, dry decay rate, WATCH 6 h/3 h, RISK 24 h/12 h, max dt 300 s."
- **Claude's response:** Claude listed eight interpretations to confirm. In #2 it read 80% as "favorable" and **90% as "wet"**, the level that counts toward wet hours and flags condensation. In #7 it added `dt` to wet hours without converting seconds to hours.
- **My judgement:** I corrected both before the header was written: "Approved with changes: #2: 90% is not condensation. At surface RH ≥ 90% (and favorable), wet_hours accumulates at 2× rate. Add a named constant for that multiplier. Condensation stays as in #3. #7: dt_s is seconds, so convert to hours. While favorable, wet_hours += dt_h (× the multiplier if ≥ 90%). While not favorable, wet_hours -= decay × dt_h, floored at 0. Name the decay constant per hour. #8: use bool from <stdbool.h>. Everything else as you described. Write the header, compile-check it, don’t commit." Condensation is a separate test (surface temperature at or below the dew point), and treating 90% as condensation would have reported water on surfaces that were only damp.
- **Outcome:** `mold.h` with `MOLD_WET_RATE_MULTIPLIER`, hours-based accumulation and `bool` flags. Commit `fb851f8` "M3: define mold analysis interface".

## Episode 5: Claude caught a test in my spec that could never fail

- **Date / transcript:** Oct 29, 2026, 18:07 [2026-10-30T00:07Z], `0db36b85-2bda-4786-9678-4d50abd31b99.jsonl`
- **My prompt:** My spec for the level state machine included a no-flapping test that started at OK with wet hours at 5.9 and alternated wet and dry steps around the 6-hour threshold.
- **Claude's response:** Its plan flagged "**One deviation from your spec:** for no flapping you said to start OK at 5.9. Wet and dry steps are capped at 300 s, so 5.9 can't get near 6 and the test would never cross the boundary. I'd start at 5.97 instead. Each cycle is a 150 s wet step (+0.0417 h at 1×) and a 300 s dry step (−0.0417 h), so wet hours swing across 6.0 on every cycle… A real flapper would fail this."
- **My judgement:** I didn't approve it straight away. I asked Claude to explain where 5.97 came from. Its answer showed the arithmetic: one capped wet step adds at most 0.0833 h, so from 5.9 the best you can reach is 5.983, and "the test would pass trivially. It wouldn't be testing for flapping at all." Any start between about 5.959 and 5.999 works. Once the numbers checked out, I approved 5.97. A passing test is only evidence if it could have failed, and mine couldn't have.
- **Outcome:** `test_level_no_flapping` crosses 6.0 on every one of 200 cycles and checks that the level changes exactly once. Commit `848a246` "M3: mold risk levels with hysteresis" (21 mold tests, 5,243 checks).

## Episode 6: Revised plan, rejecting an all-zero DS18B20 reading

- **Date / transcript:** Oct 30, 2026, 16:20 [2026-10-30T22:20Z], `0db36b85-2bda-4786-9678-4d50abd31b99.jsonl`
- **Claude's plan:** The DS18B20 parser would reject a CRC `NO`, a missing or malformed `t=`, the 85000 power-on value, and readings outside −55..125 °C.
- **My judgement:** I added one rule before approving: "Approved, with one addition: reject the all-zero scratchpad. If all nine bytes on line 2 are 00 (stuck-low data line), the CRC is 00 and the kernel says YES, but it isn’t a real reading. Return SAMPLE_ERR_READ and add a test with that exact two-line text. A real t=0 has nonzero config bytes, so test_parse_ok’s t=0 case should use realistic nonzero bytes. Document it in the header. Yes, update CLAUDE.md. Go ahead." Without it, a disconnected or shorted data line would be stored as a real 0.000 °C and the mold logic would think the surface was freezing.
- **Outcome:** Commit `ba505f8` "M3: DS18B20 w1_slave parser with tests". Six weeks later, during the soak's fault injection (Dec 8, data wire unplugged), the kernel produced exactly that output:
  ```
  00 00 00 00 00 00 00 00 00 : crc=00 YES
  00 00 00 00 00 00 00 00 00 t=0
  ```
  The reader rejected it, logged `sensor error`, and the hub switched to `surface=- degraded=1` instead of analyzing a fake 0 °C. (That check was done in an SSH terminal, not in Claude Code; the output is in `evaluation/soak/fault-notes.txt` and `soak-output.txt`.)

## Episode 7: Debugging loop on real hardware, the Si7021 on the Pi

- **Date / transcripts:** Oct 30, 2026, 18:42 to 18:58 [2026-10-31T00:42Z to 00:58Z], `9749a52f-…`, `64764118-…`, `2d7bc85c-…` (all on the Pi)
- **My prompt (paraphrased):** I asked for a plan first for Linux-only I2C access and a Si7021 reader process on the Pi, keeping the pure `si7021.c` buildable on macOS. The read would send 0xF5 (humidity, no hold), wait about 25 ms, then retry the 3-byte read every 5 ms while the sensor NACKs, for up to about 100 ms, and then read the temperature with 0xE0.
- **Claude's response and the loop:**
  1. Claude checked the machine first: `/dev/i2c-1` existed and `uname -s` printed `Linux`. Its plan treated `EREMOTEIO` (the Pi's I2C driver) and `ENXIO` as "sensor not ready yet".
  2. I changed the plan: skip `make asan` (it aborts at startup on this Pi's kernel; see Gaps) and use valgrind instead, and only mark the CRC as confirmed if the live readings passed it. My CRC unit test vector had only been checked against the algorithm itself, so the real sensor was the actual proof. `CLAUDE.md` now says: "The CRC is confirmed against live sensor readings on the Pi (every live humidity reply passed it)."
  3. On the real sensor: six `--once` runs succeeded, about 35.7 %RH and 29.0 °C, and every live humidity reply passed the CRC. Pointing `--bus` at a bus with no sensor logged one error and exited 1.
  4. Claude reported that `si7021_i2c.{c,h}` "already existed as untracked files" before this session. No saved transcript shows them being written; my best guess is the VS Code extension's first attempt on the Pi, whose panel went blank. I read both files before committing them.
  5. The 29.0 °C looked wrong: the DS18B20 in the same room read 20.75 °C. The `molddet` pipeline run in the next session showed the same gap: `air=29.3C … surface=22.7C`. The Si7021 sat next to the Pi and was being warmed by it. Moving it 20–30 cm away later brought the two within ~0.6 °C (Dec 7, `evaluation/soak-insurance/soak-output.txt`).
- **My judgement:** I trusted the CRC result (it can only pass if the polynomial and init value are right) but not the temperature, because two sensors in one room shouldn't disagree by 8 °C. The analysis is fairly robust to this (surface RH depends on the dew point, which local heating doesn't change), but the logged air values were biased, so sensor placement went into the README and the limitations.
- **Outcome:** Commits `97c1e0c` "M3: Si7021 I2C reader process" and `a0331fe` "M3: molddet pipeline: sensors to mold analysis to applog".

## Episode 8: Valgrind on the Pi caught a bug in test code Claude wrote

- **Date / transcript:** Oct 30, 2026, 18:29 [2026-10-31T00:29Z], `0db36b85-2bda-4786-9678-4d50abd31b99.jsonl` (the fix, on the Mac); the valgrind run was in an SSH terminal on the Pi
- **What happened:** Every test passed normally. ASan can't start on the Pi, so I ran valgrind on the test programs there:
  ```
  ==4249== Conditional jump or move depends on uninitialised value(s)
  ==4249==    at 0x4892238: bcmp (vg_replace_strmem.c:1233)
  ==4249==    by 0x109717: test_no_air (in /home/molddetector/CS370-Term-Project/build/test_mold)
  ```
  `test_no_air` checks "nothing changed" by comparing structs with `memcmp`, but the structs have padding bytes that were never initialized, so it compared garbage and passed by luck.
- **My prompt:** "Valgrind on the Pi reports “Conditional jump or move depends on uninitialised value(s)” in bcmp from test_no_air. The memcmp compares struct padding that was never initialized. Fix the test only: memset the state and result structs to a fixed byte pattern before setting their fields, take the “before” copies with memcpy, then memcmp. Don’t change mold.c. Check that no other test memcmps structs the same way. Run make test, then valgrind --error-exitcode=1 --leak-check=full -q ./build/test_mold and show the output. Don’t commit."
- **Claude's response:** Claude fixed the test, searched `tests/` (the only `memcmp` calls were the two in `test_no_air`), and said it could not confirm the valgrind result because valgrind isn't installed on my Mac.
- **My judgement:** I committed the fix, pulled it on the Pi and reran valgrind myself rather than taking "fixed" on trust.
- **Outcome:** Valgrind on the Pi: no errors, `exit=0`. Commit `dbf524b` "M3: initialize struct padding in test_no_air (valgrind)". This is the bug in my REFLECTION.

## Episode 9: Revised plan for the hub's soak heartbeat

- **Date / transcript:** Dec 7, 2026, 19:13 to 19:30 [2026-12-08T02:13Z to 02:30Z], `0db36b85-2bda-4786-9678-4d50abd31b99.jsonl`
- **Claude's plan:** For the hub (Mechanism E part 2), Claude proposed tracking `seq` per reader stream instead of per sensor, a live-hub probe before removing a leftover socket, `0600` socket permissions, and **peak RSS** (`getrusage`) in the heartbeat. It flagged the per-stream tracking, the probe and peak RSS as the decisions it was least sure of.
- **My judgement:** I kept the per-stream tracking (the Si7021 reader shares one counter between humidity and temperature, so tracking per sensor would report a fake gap every cycle; my own spec had it wrong) and the probe. I changed the memory field and the log format: "Approved, with two changes: Heartbeat memory: on Linux report current RSS from VmRSS in /proc/self/status, labeled rss_kb. Fall back to peak RSS on macOS, labeled rss_peak_kb. The soak report has to plot RSS over 48 h, and peak can't show it staying flat. Prefix each stdout status line with log_timestamp too, since the E soak won't use ts. Everything else as planned, including per-stream seq tracking, the live-hub probe, and the noted limitations. Go ahead."
- **Outcome:** Commit `aab82b4` "M4: hub aggregates sensor samples over IPC with staleness detection" (16 `hub_state` tests, 286 checks). Over the 49-hour soak, current RSS stayed at 1,716 KB in every heartbeat (`evaluation/soak/hub-heartbeats.txt`), which peak RSS could not have shown.

## Episode 10: Supervisor, orphan protection and a silent Linux macro bug

- **Date / transcript:** Dec 7, 2026, 19:33 to 19:41 [2026-12-08T02:33Z to 02:41Z], `0db36b85-2bda-4786-9678-4d50abd31b99.jsonl`
- **Claude's plan:** A supervisor that starts the hub, waits for it with a connect probe, starts both readers, reaps deaths with a `waitpid(-1, WNOHANG)` loop and restarts them with exponential backoff. Its own listed limitation: if the supervisor is `kill -9`'d, the children keep running.
- **My judgement:** That limitation causes a real failure: orphaned children keep the old hub alive, so a restarted supervisor's new hub sees it, refuses to start, and crash-loops. I added: "Approved, with one addition: on Linux, in the child after fork and before execv, call prctl(PR_SET_PDEATHSIG, SIGTERM) inside #ifdef linux. Then check getppid() still equals the supervisor's pid, and _exit if not (in case the supervisor died before the prctl). That way a kill -9'd supervisor doesn't leave orphans that block the next hub. Document that this is Linux-only and that macOS keeps the limitation. Keep --w1-dir/--bus passthrough, the connect probe, and the process groups. Go ahead." My prompt had a bug in it: it says `#ifdef linux`. Claude caught that the bare `linux` macro isn't defined under `-std=c17`, so doing what I literally asked would have silently compiled the protection out on the Pi, and used `__linux__` instead. It also caught that a blocked signal mask survives `exec`, so without resetting it the children would never have seen SIGTERM.
- **Outcome:** Commit `1c72af0` "M4: supervisor restarts hub and readers with backoff". On the Pi, the supervisor started the hub and both readers against the real sensors and shut them down cleanly; in the soak it restarted the `kill -9`'d Si7021 reader within the same second (`evaluation/soak/soak-output.txt`, 2026-12-08 12:08:19). I then wired Moises's `applog_prune` (merged in PR #14) into the hub exactly as his header documents, without changing `src/store/`: commit `d536123`.

---

## Gaps (things I could not find)

- **Rejected diff:** in my transcripts I rejected or changed several *plans* before code was written (Episodes 2, 4, 9, 10), but I never rejected a diff after Claude had already applied it. Episode 2 is the closest: a proposed Makefile change that I turned down and replaced.
- **Hardware debugging outside Claude Code:** the hardest hardware problem, the DS18B20 showing only fake `00-400000000000` / `00-800000000000` devices because the 4.7 kΩ pull-up was wired in series with the data wire instead of bridging data to 3.3 V, was debugged at the bench with SSH commands and a multimeter (4.57 kΩ between the yellow and red wires after the fix), not in a Claude Code session. The same is true of discovering that ASan aborts at startup on the Pi kernel with both GCC and Clang, the 48-hour soak, the fault injections, the ice-pack test and the timing and storage measurements on the Pi. Their raw output is in `evaluation/`.
- **Review of Moises's work:** besides Episode 1, my reviews were the macOS test report (Episode 3) and approving his retention PR #14, which I merged and then integrated into the hub (Episode 10). I approved the PR without asking him questions in writing.
- **`si7021_i2c.{c,h}`:** these two files existed before my first saved Pi session (Episode 7). I can't point to the transcript that wrote them.
- `097187d3-3246-432a-b2fc-96c76b2b20b0.jsonl` and `2c5e7a28-cb16-402f-bb74-aedbc1985e18.jsonl` contain no development work.
