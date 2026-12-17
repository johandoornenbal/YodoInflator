# YodoInflator

A stereo VST3 for Apple Silicon Macs built from [JS Inflator](https://github.com/Kiriki-liszt/JS_Inflator) and the [ToTape Studio](https://github.com/johandoornenbal/tape) JUCE editor. This independent adaptation has its own plugin ID. Existing JS Inflator sessions do not automatically migrate.

![Native editor with sample settings and a learned loudness adjustment](docs/ui-preview.png)

## Controls

Start with Effect at 0% and raise it to mix in the shaped signal. Input (±12 dB) drives both paths. Output (−12 to 0 dB) follows the mix. Link Input / Output offsets manual input changes within the available output range. Double-click to reset a fader or type a value above it. The size menu saves 75%, 100% or 125% with the session.

Curve (−50 to +50) adjusts the waveshaper. The centre display includes Input, Output, Clip, Curve, Effect and Effect In. Grid lines mark zero and ±1. Band Split traces a 1 kHz sine through the crossovers at a reference rate of 96 kHz. The dot shows the strongest input sample in the most recent block and its latency-aligned processed value before LUFS compensation. Actual audio can depart from the reference because of frequency content and oversampling. Clip limits the driven input and shaped signal to unity. With Clip off, signals beyond unity fold back and reach zero at twice full scale on the fully wet single-band path. Band Split processes three bands separately at 240 Hz and 2.4 kHz crossovers. Effect In switches shaping while retaining gain and filtering.

Select 1x, 2x, 4x or 8x oversampling. Max Phase selects the longer r8brain filters above 1x. Change modes with playback stopped because the filters reset and host latency changes. At 1x latency is zero. At 2x, 4x and 8x it is 49, 56 and 60 samples respectively, or 3388, 3431 and 3465 with Max Phase.

## Comparing sounds

Play a representative passage and click Learn Match. Finish after at least three seconds of accepted audio or let it collect 15 seconds. The fixed correction is capped at ±24 dB. Relearn after changing settings. Match toggles compensation and Reset Match clears it. Listen switches between the processed sound and the latency-aligned original. Watch the output meters for overload after applying gain.

Save A and Save B capture controls and learned correction independently. Blind Compare randomizes the two slots and hides the panel. Switch between 1 and 2, then Reveal to see which you chose. Reset to Default restores the DSP controls and leaves comparisons and learned gain intact.

## Build and install

Close your DAW. On a native Apple Silicon terminal with Xcode Command Line Tools and CMake 3.22+ run

```sh
bash scripts/build-sign-install-mac.sh
```

This builds, tests, ad-hoc signs and installs to ~/Library/Audio/Plug-Ins/VST3/YodoInflator.vst3. Restart or rescan your DAW. For an extracted GitHub Actions bundle use

```sh
bash scripts/build-sign-install-mac.sh --install-only "/path/to/YodoInflator.vst3"
```

For a local JUCE 8.0.12 checkout append -DJUCE_PATH=/path/to/JUCE to the build command. The Debian cloud setup and environment scripts follow the other Yodo projects. CTest runs the LUFS reference and native wrapper checks and generates ui-preview.png in the build directory.

See [third-party notices](THIRD_PARTY.md) and [GPLv3](LICENSE) before distribution.
