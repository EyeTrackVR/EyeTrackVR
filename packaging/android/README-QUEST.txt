EyeTrackVR for Quest (Android)
==============================

Build (Windows):   packaging\android\build.bat            -> release\<version>\EyeTrackVR-<version>-quest.apk
Build and install: packaging\android\build.bat --install  (Quest in developer mode, plugged in)

The app shows up on the headset under Library > Unknown Sources.

Plug the eye cameras into the headset's USB-C port (a hub for two), open the app
and pick a setup. The cameras page has a dropdown per eye to choose its camera;
one camera is enough (leave the other eye on "No camera").

  PC VR, PC tracks     cameras -> PC (hmdcam://left and hmdcam://right).
                       PC: Setup wizard > Rescan.
  PC VR, headset tracks
                       the headset runs the NEXT model, the PC does the rest
                       (calibration, settings, OSC). Confirm the PC on the
                       headset, then say Yes when the PC asks to switch to it
                       (or PC: Setup wizard > Rescan), NEXT tracker.

Changing setup on the headset later: the PC app asks once and one Yes swaps its
camera sources to match. ("Headset only", tracking for VRChat on the headset
itself, is not offered in this build.)

The headset and the PC must be on the same network. Source: native\quest_app.
Needs Horizon OS v69 or newer. The build needs a JDK 17+ and git; it fetches the
calibration scene's source (EyeTrackVR-Calibration-Overlay) from GitHub, or
uses the checkout named by ETVR_OVERLAY_SRC.

Other Android headsets (Pico, Pimax standalone, ...): untested, but nothing in
the app is tied to the Quest beyond its name. It is a plain Android app (arm64,
Android 10+) that reads the cameras over USB host and uses the standard OpenXR
loader for the calibration scene; the Quest-only manifest entries are ignored
elsewhere. Sideload the same APK with adb. On the PC its cameras are the hmd:// and
hmdcam:// sources, whatever the headset.

USB (UVC) cameras on Horizon OS v76 or newer: if a camera stays blocked, allow
the app under Settings > Privacy & safety > App permissions > Connected cameras.
