# Notes: azahar

## Overview

Azahar for OpenPak is OpenPak's Nintendo 3DS emulator fork, built on [Azahar](https://github.com/azahar-emu/azahar). It is an independent project. Upstream Azahar remains our base, and we merge upstream changes as they land. This is not an official Azahar release.

The fork integrates `openpak-client` (`v0.6.0`), launch-time OpenPak network profile and CA pinning, zero-dump HLE `frd`/`act` online authentication and NAT probing, HTTP + socket DNS redirection for LLE/NEX traffic, and the shared OpenPak UI/settings across desktop and Android.

**Status:** Early / experimental (`v0.3.6` release builds tagged; desktop source builds tested; live signed-in online gameplay unverified).

## Not affiliated

This is an independent project and is not endorsed by the Azahar project. It is not affiliated with Nintendo, and all trademarks belong to their owners.

## Known limitations

- Signed-in online gameplay in a 3DS title has not yet been verified end to end.
- HLE `frd` friend-list and friend-presence queries currently return an empty list.
- Automatic cloud save sync on launch/exit is retired (`openpak-client` v0.6.0); cloud saves are manual via the OpenPak window.
- Miiverse and SpotPass panels have no web link, because OpenPak serves Miiverse to consoles only.
- Invitations and News show placeholder panels.

## Contributing and support

Issues: https://github.com/openpak/azahar/issues. For anything that is not specific to OpenPak, upstream Azahar is the better place.

Security problems: report them privately to the OpenPak maintainers through the contact on https://openpak.org. Please do not open a public issue.

Upstream's contribution notes are preserved in [upstream.md](upstream.md).

## License and acknowledgements

Azahar is licensed under GPL-2.0-or-later; the full text is in `license.txt`. This fork keeps that licence. Azahar continues the work of Citra, and we credit the Azahar and Citra contributors whose code this is built on.

The original upstream README is preserved as [upstream.md](upstream.md).
