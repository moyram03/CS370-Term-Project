Individual Reflection - Rishab Karki

### Where Claude Was Most Reliable
Claude was most reliable on the parts of the project that were pure logic with a clear spec: the mold analysis (dew point, surface humidity, wet hours and the levels), the DS18B20 and Si7021 parsers, the IPC framing and the supervisor's restart backoff. Each one came with real tests (5,243 checks for the mold logic alone), and because I asked for a plan before any code, I could catch misunderstandings while they were still just sentences.

It was also reliable at following the rules in our CLAUDE.md. When Moises's storage test failed on my Mac, it stopped and asked instead of "fixing" his test, because the file says never to weaken a test. A few times it caught mistakes in my own specs: a no-flapping test that could never fail, tracking sequence numbers per sensor when the Si7021 shares one counter, and `#ifdef linux`, which would have silently turned off the orphan protection on the Pi.

### Where Claude Was Least Reliable
Claude was least reliable with anything it could not see: the actual hardware. It couldn't see that my pull-up resistor was wired in series with the DS18B20's data wire, that the Si7021 was reading 4–8 °C too high because it sat next to the Pi, or that AddressSanitizer doesn't work on the Pi's kernel. It also sometimes stated things as fact without checking them, like recommending `-D_POSIX_C_SOURCE` as "the portable choice" for a macOS build problem it hadn't tested, which couldn't have worked. And when I first ran the storage benchmark on the Pi, the results reported a 0.5 µs fsync because the temp files were going to `/tmp`, which is RAM on this OS. The number looked fine until I compared it with what an SD card can physically do. Every one of these was caught by measuring on the real device, not by trusting the output.

### A Bug I Caught
The bug I caught was in a test Claude wrote, `test_no_air`. It checked that `mold_update` changed nothing when there was no air data by comparing structs with `memcmp`. Every normal test run passed. When I ran valgrind on the Pi, it reported "Conditional jump or move depends on uninitialised value(s)" in `bcmp` from `test_no_air`. The structs had padding bytes that were never initialized, so the test was comparing garbage and passing by luck.

I had Claude `memset` the structs to a fixed pattern before filling them and copy them with `memcpy`, without touching `mold.c`, then reran valgrind on the Pi myself until it was clean (commit `dbf524b`). It showed me that a passing test isn't proof the test works, and that a second tool on the real hardware can find what the first one misses.
