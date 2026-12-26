# Third-Party Licenses

This project includes or links against the following third-party software:

## 1. psprecomp
- **License**: MIT License (see `psprecomp/LICENSE`)
- **Usage**: Static recompilation toolkit and PSP HLE runtime.

## 2. Dear ImGui
- **License**: MIT License (see `deps/imgui/LICENSE.txt`)
- **Usage**: Native PC overlay UI, settings menu, and First-Run ISO Setup.

## 3. MaiAT3PlusDecoder
- **License**: GNU Lesser General Public License v2.1 (see `deps/maiatrac3plus/COPYING.LGPLv2.1`)
- **Copyright**: Copyright (c) 2013 ryuukazenomai
- **Usage**: Native real-time ATRAC3+ audio decoding for BGM, pilot voices, and PMF cutscenes directly from the user's ISO.

## 4. Cisco OpenH264 (Runtime Dynamic Library — `openh264.dll`)
- **License**: BSD 2-Clause License
- **Copyright**: Copyright (c) 2013, Cisco Systems. All rights reserved.
- **Usage**: Optional runtime H.264 decoding for PSP PMF cutscenes via `LoadLibraryA("openh264.dll")`.
  Official prebuilt binaries are provided by Cisco under the OpenH264 Binary License:
  https://github.com/cisco/openh264/releases

## Disclaimer
*Super Robot Wars Z2: Saisei-hen* (ULJS00460) and all associated game assets, characters, audio, and trademarks are the property of Bandai Namco Entertainment Inc. and their respective copyright holders. This project contains **no copyrighted game assets, ROMs, ISOs, or Sony decryption keys**. Users must provide their own legally obtained copy of the game.
