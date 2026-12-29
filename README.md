# Looperlative Rainbow Meter

![Rainbow Meter pedal](modgui/screenshot-rainbow-meter.png)

An LV2 level watcher for the LoopPad / MOD device. Two stereo inputs, **no
outputs at all**, one footswitch, and a colour.

| | |
|---|---|
| URI | `http://looperlative.com/plugins/rainbow_meter` |
| Bundle | `rainbow_meter.lv2` |
| Audio in | 4 (two stereo pairs) |
| Audio out | 0 |
| License | GPL-3.0 |

## What it is for

There is no way, mid-set, to see whether a signal somewhere in the chain is
running too hot. This pedal answers that question with one colour on one
footswitch LED, once a second, from wherever you put it.

It is a **sink**. It produces no audio, so it is not inserted in a chain - it is
fed from a split or a send. Two pairs so one instance can watch two points, with
the switch choosing between them.

## How it works

1. Every sample of the active pair is reduced to `max(|L|, |R|)`.
2. That maximum is accumulated for one second, then **latched** and held for the
   whole of the next second while a fresh one accumulates. It is not a rolling
   window and not a decaying meter: a colour that changes continuously cannot be
   read at a glance, and reading it at a glance is the point.
3. The latched peak becomes a band on a logarithmic scale spanning
   −60 dBFS to −3 dBFS, and the band becomes a colour.
4. Pressing the switch swaps pairs. The LED shows the new selection for two
   seconds - **white** for pair A, **dark** for pair B - and metering is paused
   for that whole window, so the first colour afterwards describes a full second
   of the new pair rather than a second straddling both.

## The colour ladder

| Peak | Colour | RGB |
|---|---|---|
| ≥ −3 dBFS | red — back off | `FF 00 00` |
| −12 … −3 | yellow | `FF FF 00` |
| −21 … −12 | green | `00 FF 00` |
| −33 … −21 | cyan | `00 FF FF` |
| −45 … −33 | blue | `00 00 FF` |
| −60 … −45 | magenta | `FF 00 FF` |
| < −60 | dark | `00 00 00` |
| press, pair A | white | `FF FF FF` |
| press, pair B | dark | `00 00 00` |

Six bands and not a gradient, and every channel 0 or 255, because the pad's LED
channels are three levels and not 256: `padd.c`'s `pad_intensity()` maps exactly
255 to `LED_BRIGHT`, 1..254 to `LED_DIM` and 0 to `LED_OFF`, so any intermediate
value collapses and neighbouring hues become the same colour. An orange band at
`FF 80 00` would be indistinguishable from the yellow one - which is why the
rainbow runs magenta → red and skips orange, and why magenta stands in for
violet.

Restricting to the saturated corners also lands every band on one of the eight
`LV2_HMI_LED_Colour` entries, so stock MOD firmware with no `set_led_rgb` shows
the *same* six colours rather than merely similar ones.

Below −60 dBFS the LED is dark, which is briefly ambiguous with the pair-B press
confirmation. That is deliberate: the confirmation resolves within two seconds,
and a silent input has nothing to report anyway.

## Controls

| Symbol | Direction | Range | Description |
|---|---|---|---|
| `select` | in, control | 0–1, toggled + trigger | Momentary. Each press swaps the active pair. |
| `level` | out, control | −90 … 0 dB | The latched peak for the second just ended. `connectionOptional`. |
| `active_pair` | out, control | 1 or 2, integer | Which pair is being watched. `connectionOptional`. |

`select` carries `pprops:trigger` and is rising-edge detected in `run()`, so it
must return to 0 between presses or the second press produces no edge.

Two things follow from that which are worth knowing:

- **A trigger port arrives HIGH at startup.** mod-host hands trigger ports to
  the first `run()` after a restart already sitting at 1.0. `run()` seeds its
  edge detector from the actual port value on that first call rather than
  assuming 0, because reading it as a press would bring the pedal up watching
  pair B after every reboot.
- **The selection is not saved.** The plugin declares no `state:interface`. A
  pedalboard reload starts on pair A.

## The LED

**The LED does nothing until `select` is addressed to a hardware footswitch in
mod-ui.** That is by design - there is no `mod:footswitch` designation in LV2,
and a plugin learns which actuator it is on only through MOD's HMI
`addressed()` callback. Until then the pedal still meters and still drives its
own on-screen ladder.

Two lines in `rainbow_meter.ttl` make it possible at all:

```turtle
lv2:optionalFeature hmi:WidgetControl ;
lv2:extensionData hmi:PluginNotification ;
```

The second is load bearing. mod-host only asks a plugin for its notification
interface if the plugin advertises it, and without that line every addressing to
a hardware actuator silently does nothing.

Painting happens on a 20 Hz thread and never in `run()`: `set_led_rgb` takes a
mutex inside mod-host and writes to a shared-memory ring, neither of which
belongs on the audio thread. 20 Hz against a meter that steps once a second is
there for the press confirmation, which is the only sub-second event the pedal
has; an unchanged colour sends nothing at all, so almost every wakeup is free.

`lv2-hmi.h` is vendored beside the source. It is MOD's `mod-host` header plus
LoopPad_Jack's `0005-hmi-add-a-set_led_rgb-widget-call.patch`; the RGB call is
guarded on `size >= LV2_HMI_WIDGETCONTROL_SIZE_SET_LED_RGB` so a stock host
falls back to the eight fixed colours. A layout disagreement with mod-host's own
copy would send calls through the wrong vtable slot, so the two must stay in
step.

## MOD pedal UI

`modgui/` draws the pedal in pure CSS - a graphite body, the six-segment ladder,
a dB readout and an A/B lamp pair. There are no output jacks on the face,
because there are no output ports.

`level` and `active_pair` are output control ports, and mod-ui has no
declarative widget for those: `modgui:monitoredOutputs` makes it issue
`monitor_output` and forward the values, and `setOutputPortValue` then only
calls `triggerJS`. So `modgui/javascript.js` is the entire route from the DSP to
the pedal face. It carries its own copy of the band table - **change one, change
the other**, or the face and the footswitch disagree about the same signal.

`modgui/icon-rainbow-meter.html` may contain no Mustache syntax outside a real
tag, **HTML comments included**. Mustache has no host-side notion of a comment:
it parses the whole file, so a section tag written as prose opens a section that
is never closed, `Mustache.render()` throws, and the pedal silently cannot be
dragged onto the board - with no request and no log line. `verify-bundle.py`
gates that.

## Building

For the device:

```sh
./build-mod.sh                      # build + validate + tarball
./build-mod.sh --deploy root@HOST   # ...and install it
```

Needs the LoopPad rootfs toolchain (`LOOPPAD_ROOT`, default
`~/Sources/LoopPad_Unified`). Three gates abort the build, each standing for a
failure that is silent on the device: a `.so` that is not `ARM aarch64`, a
missing modgui, and a manifest that does not declare exactly one plugin URI.
Then `tools/verify-bundle.py` loads the bundle through lilv - the exact
discovery path mod-host and mod-ui use.

Natively, for development:

```sh
make            # bundle in rainbow_meter.lv2/
make test       # offline DSP checks against the real LV2 entry points
make verify     # lilv verification of the native bundle
make images     # regenerate the screenshot and thumbnail
make install    # copy to ~/.lv2
```

`make test` is not a smoke test. Its checks stand for specific silent failures:
the startup-high trigger, a block length assumed to be 48000 rather than derived
from the host rate, a peak that follows the signal instead of latching, an
inactive pair that is metered anyway, a confirmation window that does not
actually pause accumulation, and `connectionOptional` ports being NULL.

## Technical details

- `run()` never allocates, locks or does I/O. The LED thread exists so that
  stays true.
- Block and confirmation lengths are derived from the host rate, so a 96 kHz
  host still gets a one-second block. There is a check for exactly this.
- The audio-thread side publishes one packed atomic word holding both the band
  and the pair, so the LED thread never reads a band from one moment and a pair
  from another.
- The LED thread is started in `activate()` and joined in `deactivate()`, so a
  deactivated pedal stops painting. `cleanup()` joins it too, because a host
  tearing everything down may never call `deactivate()`.
- A failed `pthread_create` is not fatal: the pedal still meters and still
  drives its modgui, it just has no hardware LED.
- `libpthread` folds into libc on the rootfs glibc, so the cross build's
  `NEEDED` list is still only `libm`, `libc` and the loader - which is all the
  device has.

## Building without the LoopPad system tree

`build-mod.sh` makes the version that runs on the LoopPad. It needs the LoopPad
system's own build tree, which is not public. To build for an ordinary Linux
computer you only need a C/C++ compiler and the LV2 headers (`lv2-dev` on Debian
and Ubuntu):

```sh
make
```

### For 64-bit ARM Linux

Ubuntu's own ARM cross-compiler works (tested on Ubuntu 24.04):

```sh
sudo apt install make gcc-aarch64-linux-gnu lv2-dev
make clean
make CC=aarch64-linux-gnu-gcc
```

This replaces any PC build in `rainbow_meter.lv2/`. Copy that directory to
`~/.lv2/` on the ARM computer. Built on Ubuntu 24.04, the plugin needs glibc
2.34 or newer there. It has not been tried on a LoopPad; `build-mod.sh` is still
the way to build for that.

## License

Copyright (C) 2026 Robert Amstadt

This program is free software: you can redistribute it and/or modify it under
the terms of version 3 of the GNU General Public License, as published by the
Free Software Foundation. It comes with NO WARRANTY. See [LICENSE](LICENSE).

`lv2-hmi.h` is by Filipe Coelho (falkTX), Copyright (C) 2021-2023, from
[mod-host](https://github.com/mod-audio/mod-host), with one call added for the
LoopPad. It stays under its own ISC license, which is at the top of the file.

On the device the pedal uses the footswitch picture that ships with
[MOD Audio's mod-ui](https://github.com/mod-audio/mod-ui). It is not part of
this repository.
