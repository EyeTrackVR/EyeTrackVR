# EyeTrackVR OpenXR layer

An implicit OpenXR API layer that gives OpenXR games EyeTrackVR's gaze through
`XR_EXT_eye_gaze_interaction`, on any runtime: VDXR, WMR, Pimax, Monado, WiVRn, SteamVR.

- It's active only when the game (or Quad-Views-Foveated) enables eye gaze and the runtime
  has no working eye tracking of its own. Otherwise it passes everything through.
- It reports each OpenXR app to EyeTrackVR (`src/status.h`), so the app can show what each game
  gets.
- EyeTrackVR installs it per user while **Foveated rendering support** is on.

## Quad views

[Quad-Views-Foveated](https://github.com/mbucchia/Quad-Views-Foveated) sits above this layer and
reads gaze from it. Start EyeTrackVR before the game: QVF checks for eye tracking once, at
startup. Games run as administrator don't load per-user layers.

## Build and test

```bash
cmake -S native/openxr_layer -B build/openxr_layer -DCMAKE_BUILD_TYPE=Release -DETVR_LAYER_TESTS=ON
cmake --build build/openxr_layer --config Release
build/openxr_layer/tests/gaze_probe 20 --direct <layer library> <fake_runtime library>
```

| Variable | Effect |
|---|---|
| `ETVR_PROBE_QVF=1` | probe uses gaze the way QVF does |
| `ETVR_PROBE_LAYER_TWICE=1` | `--direct` puts the layer in the chain twice |
| `FAKE_RUNTIME_EYE_GAZE=1` / `unsupported` | fake runtime with working / unsupported eye gaze |
| `ETVR_GAZE_LAYER_FORCE=1` | serve EyeTrackVR's gaze even if the runtime has its own |
| `ETVR_GAZE_LAYER_NO_STATUS=1` | no status reports |
| `ETVR_GAZE_LAYER_QUIET=1` | no log lines |
| `DISABLE_XR_APILAYER_EYETRACKVR_eye_gaze=1` | layer off |
