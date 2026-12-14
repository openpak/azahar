# Evidence: azahar

## Verified components

- **Desktop build & Catch2 unit tests:** Full desktop build (`-DENABLE_SDL2=ON`, `-Werror`) and `ctest` suite ran and passed `64/64` active tests (`5` upstream DSP/Audio tests skipped due to missing `dspfirm` / audio fixture), including `OpenPakProfile redirect, override, and dev domain rules` and `OpenPak3DSIdentity encoding, friend codes, JSON, and device persistence`.
- **Live OpenPak endpoints & protocol probes:**
  - `GET https://openpak.org/api/v1/network/profile?platform=3ds` returned HTTP `200` with `ca.sha256 = fb0f96c9ae7576067734b9addaac53a742267fe3ada13b60f2e0645d4d32ff32`.
  - Live `POST https://nasc.openpak.org/ac` verified with pinned `ca.pem` returned HTTP `200` with NASC-encoded response (`returncd=102` for unauthenticated test credentials).
  - Live UDP NNCS NAT probe (`nncs1:10025`, `nncs1:10125`, `nncs2:10025`) completed cleanly with consistent external port mapping.
- **Title boot & launch-time network profile/CA pinning:** Launched Mario Kart 7 (`0004000000030800`) on Linux desktop (Wayland + Vulkan RADV); logged `network profile: fetched v1 for 3ds` and verified `openpak/ca.pem` pinned on disk matching `fb0f96c9...`.

## Not verified yet

- End-to-end signed-in 3DS online gameplay/matchmaking in a running title (blocked pending live `nn-account` deployment and an active signed-in test session).
- Android APK build/runtime testing of the updated `openpak_native.cpp` JNI path.
- Real-NAND LLE eShop, BOSS, or Miiverse requests end to end.
