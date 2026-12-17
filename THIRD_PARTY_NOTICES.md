# Third-party notices

xbStreamTV's own code is MIT-licensed (see `LICENSE`). The Fire TV APK also contains the
components below; their licence texts are in `licenses/` (in the repository, and in the APK
under `assets/licenses/`).

| Component | Licence | Used as | Source |
|---|---|---|---|
| libdatachannel (with libjuice) | MPL-2.0 | WebRTC, linked statically | https://github.com/paullouisageneau/libdatachannel |
| usrsctp | BSD-3-Clause | SCTP for libdatachannel | https://github.com/sctplab/usrsctp |
| libSRTP | BSD-3-Clause | SRTP for libdatachannel | https://github.com/cisco/libsrtp |
| plog | MIT | logging in libdatachannel | https://github.com/SergiusTheBest/plog |
| nlohmann/json | MIT | JSON | https://github.com/nlohmann/json |
| SDL2 | zlib | window, input and audio output, `libSDL2.so` | https://github.com/libsdl-org/SDL |
| Opus | BSD-3-Clause | audio decoding, linked statically | https://opus-codec.org |
| curl | curl (MIT-style) | HTTPS, linked statically | https://curl.se |
| OpenSSL 3 | Apache-2.0 | TLS, linked statically | https://www.openssl.org |
| Mozilla CA certificate list (curl's `cacert.pem`) | MPL-2.0 | root certificates for HTTPS | https://curl.se/docs/caextract.html |
| stb_truetype, stb_image | MIT / public domain | text and image rendering | https://github.com/nothings/stb |
| QR Code generator | MIT | sign-in QR code | https://www.nayuki.io/page/qr-code-generator-library |
| LLVM libc++ (Android NDK) | Apache-2.0 with LLVM Exceptions | C++ runtime, linked statically | https://libcxx.llvm.org |

**MPL-2.0 (libdatachannel, libjuice, the CA certificate list):** used unmodified; source at
the links above. The MPL-2.0 text is `licenses/libdatachannel-MPL-2.0.txt`.

**Fonts** are not bundled: the app uses the fonts already installed on the Fire TV.

The repository also still contains the webOS sources it was forked from (which use SS4S,
LGPL-3.0); none of that is in the APK.

## Acknowledgements

The Xbox sign-in and streaming protocol implementation follows the open-source work of
[unknownskl](https://github.com/unknownskl) — [Greenlight](https://github.com/unknownskl/greenlight),
[xbox-xcloud-player](https://github.com/unknownskl/xbox-xcloud-player) and
[xal-node](https://github.com/unknownskl/xal-node) (MIT) — whose public client ID is used for
sign-in. This project is a fork of [xbStreamTV for LG webOS](https://github.com/TDGalea/xbStreamTV).
Low-latency decoding follows [Moonlight for Android](https://github.com/moonlight-stream/moonlight-android).

xbStreamTV is not affiliated with or endorsed by Microsoft or Amazon. Xbox is a trademark of the
Microsoft group of companies.
