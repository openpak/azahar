# Deploy: azahar

## Connecting to OpenPak

Create an account at https://openpak.org. In the emulator, use the OpenPak menu (left of Help) to sign in (two-factor authentication supported), then turn on the connection switch under **Configure → General → OpenPak**. The connection cannot be changed while a game is running. A first interactive launch asks once whether to connect.

- **Zero-dump HLE mode:** Works without dumped 3DS NAND certificates or AES keys; Azahar persists your OpenPak 3DS identity and a synthetic local device profile automatically.
- **Real-NAND / LLE mode (optional):** Place your own console-dumped `ClCertA` and `keys.txt` in Azahar's `sysdata` directory if running LLE system modules.
- **Game content:** You must supply your own 3DS games and any console data you choose to dump from hardware you own. OpenPak provides none and never will.

Automatic cloud save sync on launch/exit is retired (`openpak-client` v0.6.0); use the **Cloud saves** page in the OpenPak account window for manual uploads/downloads.

## Downloads

Early / experimental test builds starting at `v0.3.6` are published via `.github/workflows/openpak_release.yml` at https://github.com/openpak/azahar/releases (end-to-end signed-in online play is not yet verified). Check the releases page for available platform artifacts.

## Building from source

Build instructions are upstream's: see the Azahar wiki page "Building From Source" at https://github.com/azahar-emu/azahar/wiki/Building-From-Source.

OpenPak-specific notes:

- Clone with submodules (`git clone --recursive`) so `externals/openpak-client` is checked out.
- On Linux desktop builds, build with `-DENABLE_SDL2=ON` (used cleanly alongside `-Werror`).
- Release builds run from `v*.*.*` tags through `.github/workflows/openpak_release.yml`.
