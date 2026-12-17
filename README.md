# xbStreamTV for Fire TV

Stream your Xbox One / Series S/X to a Fire TV over your home network.

This is a fork of [xbStreamTV](https://github.com/TDGalea/xbStreamTV), the LG webOS app, ported to Fire TV.
Same app, same screens, same sign-in; the video, audio and input parts are rewritten for Android.

**Status: experimental.** It's only been tested on a 2nd-gen Fire TV Stick (Fire OS 5, 2016 hardware) with a Stadia controller.
It works well enough to play, but newer Fire TVs and other controllers are untested - reports welcome.

## Installing

**Requirements**

- A Fire TV with ADB debugging turned on (Settings → My Fire TV → Developer options), and a computer with `adb`.
- An Xbox One or Series S/X on the same network, with **Remote features** enabled.
- A Microsoft account signed in on that Xbox.

**Steps**

1. Download the `.apk` from the [latest release](../../releases/latest).
2. `adb connect <fire-tv-ip>`, then `adb install -r uk.co.tdgalea.xbstreamtv_<version>.apk`.
3. Open xbStreamTV from Your Apps and sign in by scanning the QR code (or entering the code at https://microsoft.com/link).

The app's log is in logcat: `adb logcat -s xbstreamtv`.
For verbose logging (stream statistics every 5 s), run `adb shell setprop debug.xbstreamtv 1` and restart the app. Please attach the log to bug reports.

## Using it

Pick your console on the start screen and press Select to stream.

**Controllers** (Bluetooth or USB) work as an Xbox controller, sticks and triggers included.
Press View + Menu together to open the in-app menu (disconnect or quit).

**The remote** also works as a controller while streaming:

| Remote | Xbox |
|---|---|
| D-pad | D-pad |
| Select | A |
| Back | B |
| Play/Pause | Xbox button |
| Rewind | View |
| Fast-forward | Menu |
| Menu (≡) | In-app menu |

Settings has the maximum bitrate (lower it if the picture breaks up on WiFi) and the audio buffer.

## Known limitations

- **Controller Home / Guide button:** Fire TV takes it straight to the Fire TV home screen and apps can't catch it. Use Play/Pause on the remote for the Xbox button.
- **Latency:** the 2nd-gen Stick's video decoder holds about 100 ms of video on top of the network and TV. Newer Fire TVs should do better.

## Building

Needs a JDK, CMake, Ninja, and the Android SDK (`build-tools;35.0.1`, `platforms;android-35`, `ndk;27.3.13750724`) at `~/android-sdk` or `$ANDROID_HOME`.

```sh
tools/fetch-deps.sh             # libdatachannel, Opus, stb, QR code generator into third_party/
tools/build-android-deps.sh     # OpenSSL, curl, libdatachannel, Opus, SDL2 for armeabi-v7a
tools/build-apk.sh              # -> build/uk.co.tdgalea.xbstreamtv_<version>.apk
```

Without a release key, `build-apk.sh` signs with a local debug key. Android only installs an update over an app signed with the same key, so to switch between your own builds and release builds, uninstall first (you'll need to sign in again).

Releases: push a tag `vX.Y.Z` and GitHub Actions builds a release-signed APK into a draft release.

## Credits

The streaming protocol details come from unknownskl's open-source [Greenlight](https://github.com/unknownskl/greenlight), [xbox-xcloud-player](https://github.com/unknownskl/xbox-xcloud-player) and [xal-node](https://github.com/unknownskl/xal-node); sign-in uses xal-node's public OAuth client ID.

This project is not affiliated with or endorsed by Microsoft or Amazon.

## Licence

MIT — see [LICENSE](LICENSE). Bundled third-party components and their licences are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md); the texts are in `licenses/` and inside the APK.
