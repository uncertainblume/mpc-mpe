# MPE Stack: several copies of a plugin on one track

MPE Bridge needs one track per copy of an instrument. MPE Stack puts the copies *inside* one
plugin: the MPC sees a single instrument on a single plugin track, and each MPE note is played
by its own copy, with its own bend, Y and pressure.

```
LinnStrument ─► one plugin track: MPE Stack ─┬─ copy 1
                                             ├─ copy 2      one note each,
                                             ├─ copy 3      summed to the track
                                             └─ copy 4
```

**Status: a prototype that has not been on an MPC.** It passes its own test and the SDK 1.2 host
simulator on a computer, wrapped around the SDK's Simple Synth. The ARM libraries compile; nobody
has loaded them.

## What it can hold

| Instrument | Works? |
|---|---|
| Third-party plugins (SDK or community VST2, "External Plugins") without MPE | Yes, in principle: they are libraries, and any program may load a library |
| Plugins that already have MPE (SurgeXXL, MPE Synth, ...) | No need: one copy already does it |
| **Akai / AIR built-in instruments (Fabric XL, OPx-4, Hype, ...)** | **No.** As far as anyone has found they are part of the MPC program itself, not libraries, and the SDK has no call for creating one. See docs/research.md, "SDK 1.2 and MPC 3.11" |

## Make one

```
tools/setup_sdk.sh                                     # once
tools/make_stack.py "<Manufacturer> - VST - <Name>" --copies 4 --bend 2
```

The argument is a plugin's folder, from its zip or copied off the MPC. The result appears in
`stack/build/`; copy it into `VST2 Plugins` beside the original. The new folder contains a copy of
the original plugin, so keep it to yourself unless that plugin's licence allows sharing.

`--bend` is the wrapped plugin's *own* pitch bend range. If a slide lands on the wrong note, this
is the setting to fix (or *Out Bend* on the STACK page).

## Use it

1. Plugin track, instrument: "<Name> Stack". Track MIDI input: the controller, all channels.
   No MIDI track, no bridge, no ports.
2. The plugin's own pages work as usual and change every copy together. The added last page,
   **STACK**, holds Voices, In Bend (Auto follows the controller, else 48), Out Bend, Master Ch,
   and where Y and Z go.
3. *Chs Seen* shows the channels notes have arrived on. It must show several, such as "2-5". If it
   shows only "1", the track is not delivering MPE and the stack can only play ordinary chords.

## Limits

- **CPU.** N copies cost N times one copy, and they run one after another on one audio thread.
  Four separate tracks can be spread over the MPC's processor cores; a stack cannot. A heavy
  synth may therefore overload here while the four-track version plays. Start with 4 copies.
- Memory is also N times one copy.
- Preset *files* of the wrapped plugin are left out (they name the original). Built-in programs work.
- Each copy has its own effects, LFOs and arpeggiator. An arpeggiator hears one note per copy.
- A plugin that opens its own MIDI ports opens N sets.
- As with any plugin, a crash in the wrapped one takes the MPC program down. Save first.
