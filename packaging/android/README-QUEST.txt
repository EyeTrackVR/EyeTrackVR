EyeTrackVR for Quest (Android)
==============================

Build (Windows):   packaging\android\build.bat            -> release\<version>\EyeTrackVR-<version>-quest.apk
Build and install: packaging\android\build.bat --install  (Quest in developer mode, plugged in)

The app shows up on the headset under Library > Unknown Sources.

Plug the eye cameras into the Quest's USB-C port (a hub for two), open the app
and pick a setup. The cameras page has a dropdown per eye to choose its camera;
one camera is enough (leave the other eye on "No camera").

  PC VR, PC tracks     cameras -> PC (questcam://left and questcam://right).
                       PC: Setup wizard > Rescan.
  PC VR, Quest tracks  the Quest runs the NEXT model, the PC does the rest
                       (calibration, settings, OSC). Confirm the PC on the
                       Quest, then PC: Setup wizard > Rescan, NEXT tracker.
  Quest only           eye data -> VRChat on the headset. Calibrate on the
                       Quest (Smart Calib dots), turn on OSC in VRChat.

The Quest and the PC must be on the same network. Source: native\quest_app.
Needs Horizon OS v69 or newer. The build needs a JDK 17+ and git; it fetches the
calibration scene's source (EyeTrackVR-Calibration-Overlay) from GitHub, or
uses the checkout named by ETVR_OVERLAY_SRC.

Smart Calib runs on the Quest are saved (numbers only, newest 20) in
Android\data\org.eyetrackvr.quest\files\smartcal.

USB (UVC) cameras on Horizon OS v76 or newer: if a camera stays blocked, allow
the app under Settings > Privacy & safety > App permissions > Connected cameras.
