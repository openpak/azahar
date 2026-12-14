# Protocol: azahar

## Host map, CA pinning, and network profile

- **Connection switch (`use_openpak_network`):** Enables OpenPak redirection across `http:C`, `soc:U`, `frd:u`/`frd:a`, and `act:u`/`act:a`.
- **Network profile (`GET /api/v1/network/profile?platform=3ds`):** Conditional fetch at launch and on manual refresh; validates server IP literals, `redirect.suffixes`, `redirect.exact`, `redirect.never`, `redirect.overrides`, and `ca.{url,sha256}`. Caches to `<ConfigDir>/openpak_network_profile.json` and pins `<ConfigDir>/openpak/ca.pem` by SHA-256.
- **DNS & HTTP rewriting:** `http:C` (`MapHost`) and `soc:U` (`MapSocketHost`) rewrite `.nintendowifi.net` / `.nintendo.net` (including `.dev.nintendowifi.net` and `.dev.nintendo.net`) to `.openpak.org`, honoring `redirect.never` and `redirect.overrides`. Requests to `openpak.org` / `.openpak.org` include `X-OpenPak-Client`.
- **Empty `ClCertA` fallback:** If dumped `ClCertA` or AES keys are missing, `http:C` connects over TLS without mTLS instead of passing empty/unparsed client certs.

## Zero-dump HLE (`frd:u`/`frd:a`, `act:u`/`act:a`, identity)

- **3DS identity (`OpenPak3DSIdentity`):** Persisted in `<ConfigDir>/openpak_3ds_identity.json` (`0600`) from `GET /api/v1/me/3ds`, converting `password_cache` base64 to 64 hex chars and mapping PIDs to 3DS SHA-1 friend codes.
- **Device identity:** Uses dumped NAND `LocalFriendCodeSeedB` + `SecureInfoA` when valid; otherwise generates and persists a synthetic `0x110`-byte LFCS-shaped `fcdcert`, `'C'`-prefixed serial, and `001b7a...` MAC in `<ConfigDir>/openpak_3ds_device.json`.
- **NASC (`POST https://nasc.openpak.org/ac`):** HLE `frd:Login` (title `0004013000003202`, GSID `00003200`), `frd:RequestGameAuthentication` (`LOGIN`), and `frd:RequestServiceLocator` (`SVCLOC`) verify TLS with pinned `ca.pem`, send NASC-base64 URL-encoded form parameters (`*` -> `%2A`) and `X-GameId`, forward raw `token`/`servicetoken`, compute time difference, and signal completion asynchronously on `Core::Timing` `core_id = 0`.
- **NNCS NAT check:** `frd:DetectNatProperties` sends Type 1/2/3 UDP probes on ports `10025`/`10125` to `ServerAddress()` and `NatAddress()`, populating `GetNatProperties` and `GetExtendedNatProperties` (`0x0036`).
- **`act:u`/`act:a`:** Serves `GetCommonInfo` (`0x0005`) and `GetAccountInfo` (`0x0006`) DataBlocks (PID, transferable ID, Mii `CFLStoreData`, NNID/screen name, country, `NfsPassword`, environment).
