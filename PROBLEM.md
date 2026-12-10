# Problem Memo - M&R (Moises Ramirez, Rishab Karki)

## The user

A person who regularly uses a washing machine at home or
a business that manages multiple washing machines, such
as a laundromat or university dormitories. The device monitors conditions around
the washing machine and nearby surfaces.

## The problem

Washing machine areas can remain warm and humid after
use, creating conditions where mold and mildew are more
likely to develop. This can cause unpleasant odors,
additional cleaning costs, health effects and possible property damage
if the conditions go unnoticed.

## Why a device

The device needs to continuously monitor the area,
including overnight and when nobody is present. A phone or a person
cannot continuously measure the local air humidity and
surface temperature without external sensors.

## The sensors

- Adafruit Si7021 humidity and air temperature sensor.
- Waterproof DS18B20 digital temperature sensor.

The Si7021 measures the surrounding air temperature and
humidity, while the DS18B20 measures surface temperature.
The readings are combined to estimate surface relative
humidity, condensation risk, and accumulated wet hours.
This allows the device to estimate mold risk over time
instead of relying on a single humidity threshold.

## The mechanisms

D - Custom storage layer: An append-only log stores
sensor readings with checksums, batched writes to disk,
crash recovery, and 30-day retention.

E - Multi-process architecture: Separate sensor processes
communicate with a hub through Unix domain sockets, while
a supervisor monitors and restarts failed processes.
This helps the device continue operating when a sensor
process fails.

We originally selected mechanism F but replaced it with
mechanism E because reliable continuous monitoring is
more important for this problem than high-rate sampling.

## The risk

The biggest risk is inaccurate mold risk estimates caused
by unreliable sensor readings or poor sensor placement.
The system detects missing or stale readings and reports
degraded operation rather than treating missing data as
safe conditions. The device estimates conditions favorable
to mold growth rather than detecting actual mold.
