# Azahar for OpenPak

Fork of upstream Azahar adding OpenPak 3DS connectivity — both zero-dump HLE online services
and real-NAND/LLE HTTP + socket redirection — along with the shared OpenPak menu, window, and
settings (`openpak-client` `v0.6.0`). Everything else stays aligned with upstream Azahar.

Builds: `vX.Y.Z` tags (`v*.*.*`) publish a GitHub Release (`.github/workflows/openpak_release.yml`).

## The connection switch and network profile

**Configure → General → OpenPak → Connect this emulator to OpenPak** (`use_openpak_network`, stored
in `qt-config.ini` under `[Data Storage]` on desktop and `config.ini` under `[OpenPak]` on
Android; locked while a game runs).

When on, `OpenPakProfile` fetches `GET /api/v1/network/profile?platform=3ds` at launch (and via
**Refresh network settings** off the UI thread), validates it against the signed client ceiling and
address rules, caches it to `<ConfigDir>/openpak_network_profile.json` (+ `.etag`), and downloads
and SHA-256-pins the OpenPak Network CA certificate to `<ConfigDir>/openpak/ca.pem` via
`OpenPakProfile::EnsureCaPem()`.

- **Host & socket redirection (`http:C` and `soc:U`):** Rewrites Nintendo suffixes, `redirect.exact`,
  `redirect.overrides`, and `.dev.nintendowifi.net` / `.dev.nintendo.net` dev hostnames to
  `.openpak.org` equivalents; entries on `redirect.never` (such as `conntest.nintendowifi.net` when
  listed) pass through untouched. `soc:U` applies `OpenPakProfile::MapSocketHost` in `GetHostByName`
  and `GetAddrInfoImpl` so NEX PRUDP/LLE hostname lookups resolve to OpenPak servers.
- **Empty `ClCertA` guard (`http:C`):** When proprietary NAND `ClCertA` or AES keys are absent (per
  upstream `#195`), HTTPS requests degrade cleanly to non-mTLS TLS instead of passing null/unparsed
  client certificates.
- All requests to `openpak.org` / `.openpak.org` send `X-OpenPak-Client` from
  `OpenPak3DSIdentity::ClientHeaderValue()` (and `User-Agent: OpenPak-Azahar` on profile/CA fetches).

## Zero-dump HLE online stack (`OpenPak3DSIdentity`, `frd`, `act`)

Azahar can authenticate and obtain NEX/service tokens without a real-NAND dump:

- **Persisted 3DS identity (`<ConfigDir>/openpak_3ds_identity.json`, mode `0600`):** Fetched from
  `GET /api/v1/me/3ds` on sign-in (`pid`, `friend_code`, `username`, `nex_password`, `password_cache`
  -> 64-char hex, `mii_name`, `mii_data`, `country`, `language`). `PrincipalIdToFriendCode` /
  `FriendCodeToPrincipalId` implement 3DS SHA-1 friend-code math.
- **Persistent synthetic console device (`<ConfigDir>/openpak_3ds_device.json`):** Used whenever
  dumped NAND `LocalFriendCodeSeedB` / `SecureInfoA` are absent; generates an LFCS-shaped `0x110`-byte
  `fcdcert`, `'C'`-prefixed serial (`CW...`), and Nintendo OUI MAC (`001b7a...`).
- **HLE Friends (`frd:u` / `frd:a`):** Implements NASC `LOGIN` (system friends title
  `0004013000003202` / GSID `00003200` and game `RequestGameAuthentication`) and `SVCLOC`
  (`RequestServiceLocator`) over HTTPS to `nasc.openpak.org/ac` verified against pinned `ca.pem`,
  using NASC Base64 (`.`, `-`, `*`) + URL encoding (`*` -> `%2A`) and verbatim `token` /
  `servicetoken` forwarding; schedules async IPC completion events via `Core::Timing` on `core_id = 0`;
  runs portable UDP NNCS NAT checks (`10025`/`10125`) for `DetectNatProperties`, `GetNatProperties`,
  and `GetExtendedNatProperties` (`0x0036`); and returns persisted identity, Mii, password, and
  caller title ID.
- **HLE Account (`act:u` / `act:a`):** Registers `GetCommonInfo (0x0005)` and `GetAccountInfo (0x0006)`
  DataBlocks backed by `OpenPak3DSIdentity` and device state.

## The OpenPak menu, window, and Android (`openpak-client` v0.6.0)

- **Sign-in & 2FA:** Desktop Qt (`src/citra_qt/openpak_host.cpp`) supports `SignInAccountOnly` plus
  two-factor authentication via `SetTwoFactorSubmitter` (`SignInAccountOnlySecondFactor`), persisting
  the 3DS identity on success and clearing it on sign-out.
- **OpenPak window:** Account (3DS Friend Code + PID), Friends, Cloud saves (manual upload/download),
  Mods (`load/mods/<title id>/`, one mod per title), Status, and placeholder panels for Invitations
  and News.
- **Cloud saves:** Automatic save upload/download around game launch/exit is retired per
  `openpak-client` v0.6.0 (`ALPHA-24`); the legacy `cloud_sync` UI toggle is hidden while keeping
  config compatibility, and manual cloud saves remain available in the OpenPak window.
- **Android (`src/android/app/src/main/jni/openpak_native.cpp`):** Mirrors identity persistence,
  retired auto-sync removal, `OpenPakProfile::ServerAddress()` NAT targeting, and profile/CA caching.

## Current limits

- Signed-in end-to-end 3DS game matchmaking against live production servers still depends on the
  matching `nn-account` server deployment and live title testing.
- HLE `frd` friends-list queries (`GetFriendKeyList`, friend presences) remain empty/stubbed.
- Miiverse and SpotPass panels have no web link.
