# Changelog — Azahar (OpenPak fork)

Only OpenPak's changes are listed; everything else is upstream Azahar. `git log` stays the
source of truth. Tags are `vX.Y.Z`; `v*.*.*` publishes a GitHub Release.

## v0.3.6 — 2026-12-14

- Zero-dump 3DS HLE online path: added `OpenPak3DSIdentity` persisted identity (`GET /api/v1/me/3ds`, SHA-1 friend codes, `password_cache` hex decoding) and persistent synthetic console device generation (`fcdcert`, `'C'` serial, `001b7a` MAC) when NAND dumps are absent.
- `OpenPakProfile`: added `server_address`, `ca.{url,sha256}` validation and SHA-256-pinned `<ConfigDir>/openpak/ca.pem` (`EnsureCaPem()`), `redirect.overrides`, `exact` matching fix, `.dev.nintendowifi.net`/`.dev.nintendo.net` -> `.openpak.org` collapsing, `MapSocketHost()`, `ServerAddress()`, `NatAddress()`, and `X-OpenPak-Client` / `User-Agent` headers.
- HLE `frd:u` / `frd:a`: implemented NASC `LOGIN` & `SVCLOC` requests against `nasc.openpak.org/ac` with pinned `ca.pem`, async completion callbacks via `Core::Timing`, UDP NNCS NAT probing (`10025`/`10125`), and `0x0036` `GetExtendedNatProperties`.
- HLE `act:u` / `act:a`: added `GetCommonInfo` (`0x0005`) and `GetAccountInfo` (`0x0006`) DataBlocks backed by OpenPak 3DS identity and device state.
- Real-NAND LLE & HTTP fixes: added `soc:U` DNS rewriting in `GetHostByName` / `GetAddrInfoImpl` and safe non-mTLS fallback in `http:C` when `ClCertA` is empty or unparsed.
- `openpak-client` updated to `v0.6.0` (`4160159`): added 2FA sign-in callback on Qt, removed retired auto-sync pull/push hooks across desktop Qt and Android JNI, and aligned Android `openpak_native.cpp` identity/NAT behavior.
- Tests: added Catch2 `[core][openpak]` unit tests in `src/tests/core/openpak.cpp`.
- CI/build: pinned workflow build inputs and made GitHub Actions workflow permissions explicit (`9565f58`).

## v0.3.5 — 2026-11-29

- Upstream bug fixes cherry-picked from `azahar-emu/azahar`:
  - Core: kernel `MapProcessMemoryEx` shared page support (#2641), AM behaviour and OOB fixes (#2648), `GetWirelessRebootInfo` fix (#2712), BOSS `GetNsDataHeaderInfo` endianness fix (#2740), NWM UDS `Common::Expected` UB fix (#2770)
  - Input & Video: SDL joystick lock order fix (#2769), rasterizer cache surface recycling fix (#2889)
  - Android: secondary display presentation flag filtering (#2751), Android 17+ local network permission request and update crash fix, `getRunningTitleId` segfault fix when system is powered off
  - Build & Packaging: modern zstd CMake target conflict fix, macOS universal dylib guard

## v0.3.4 — 2026-11-04

- openpak-client: `X-OpenPak-Client` names the OS; submodule moved to the rewritten client history
- Android: OpenPak for the 3DS family keeps desktop profile hooks and the signed ceiling
- CI: nightly builds that run only when the source changed, labelled as a label, not a version
- README rewritten for the fork; docs layout standardised

## v0.3.3 — 2026-09-26

- ci: pinned runner image, checkout@v5

## v0.3.0 to v0.3.2 — 2026-09-23 to 2026-09-24

- First OpenPak releases: the connection switch, 3DS family UX, save sync and account pages
