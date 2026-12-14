# Azahar Emulator

OpenPak's Azahar Emulator.

| | |
| --- | --- |
| Console | 3DS |
| Kind | Emulator |
| Based on | [Azahar](https://github.com/azahar-emu/azahar) (GPL-2.0-or-later) |
| Licence | As upstream, see [license.txt](license.txt) |

## What it does

- **Connection switch & network profile:** **Configure → General → OpenPak** toggles OpenPak networking (`use_openpak_network`). At launch, `OpenPakProfile` fetches `/api/v1/network/profile?platform=3ds`, validates it against the signed ceiling, caches the profile, and SHA-256-pins the OpenPak Network CA (`openpak/ca.pem`).
- **Zero-dump HLE online services:** Persists OpenPak 3DS identity (`GET /api/v1/me/3ds`) and a synthetic persistent console device profile (`fcdcert`, `csnum`, Nintendo OUI MAC), and implements HLE `frd:u`/`frd:a` (NASC `LOGIN` & `SVCLOC`, UDP NNCS NAT checks, friend-code math) and `act:u`/`act:a` (`GetCommonInfo` / `GetAccountInfo`).
- **Real-NAND LLE & HTTP/socket redirects:** Rewrites Nintendo HTTP hosts (`http:C`), socket DNS lookups (`soc:U` `GetHostByName` / `GetAddrInfoImpl`), `redirect.overrides`, and `.dev.*` domains, and connects cleanly without mTLS when dumped `ClCertA` is absent.
- **Shared OpenPak menu & window (`openpak-client` v0.6.0):** Account sign-in with 2FA, 3DS identity view, friends UI, manual cloud saves, LayeredFS mods, status, and settings across desktop and Android.

## Build

```
git clone --recursive https://github.com/openpak/azahar
```

Build steps are upstream's, see the [Azahar wiki](https://github.com/azahar-emu/azahar/wiki/Building-From-Source). See [deploy](docs/deploy.md) for OpenPak-specific notes.

## Docs

- [OpenPak architecture notes](OPENPAK.md)
- [Protocol](docs/protocol.md)
- [Evidence](docs/evidence.md)
- [Deploy](docs/deploy.md)
- [Notes](docs/notes.md)
- [Upstream README](docs/upstream.md)

## Licence

Azahar is licensed under GPL-2.0-or-later, see [license.txt](license.txt). This fork keeps that licence. OpenPak is an independent project and is not affiliated with Nintendo.

## Container user

The standalone room image runs as UID and GID 65532. Check the permissions of mounted room configuration before starting it.
