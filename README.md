# CheatRunner-ng

**PS5 cheat runner with a web dashboard for `ps-game-patch` XML patches, with a GPU DMA backend designed for firmware 14.42.**

CheatRunner-ng is a standalone ELF payload: send it to the console loader, open the HTTP dashboard (port **7422**), and it applies patches in the [illusionyy/ps-game-patch](https://github.com/illusionyy/ps-game-patch) format (`bytes`, `bytes32`, `mask`, etc.) to the memory of the running game.

Unlike classic loaders that read/write `.text` through `mdbg` or DMAP, on 14.42 retail code is execute-only (XOM/NPTXO). CheatRunner-ng uses the **GPU**: it maps a shared page visible to the GPU, temporarily rewrites that page's GPU page-table leaf to point at the physical frame of the game page, runs a `PM4 DMA_DATA` copy through `/dev/gc`, and restores the PTE. The CPU process never directly touches the execute-only page.

> **Status:** parser, planning and build are verified. The GPU DMA backend still needs to be tested on a real console: the dashboard includes **GPU Selftest**, **Dry-run** and read/write diagnostics specifically for incremental validation. See *Limitations and safety*.

---

## Features

- Detects the running game: PID, TitleID, version (`contentVersion`), executable, main module base and size.
- Recursively scans XML patches in:
  - `/data/CheatRunner-ng/patches/xml_prospero` (primary)
  - `/data/CheatRunner-ng/patches/xml`
  - `/data/CheatRunner-ng/patches` (loose files)
  - `/data/cheatrunner/patches` and `/data/elf-arsenal/patches` (compatibility)
- Lists every `<Metadata>` compatible with TitleID, `AppVer`, `AppElf`, plus its line count.
- **Dry-run**: resolves patterns and verifies memory through the selected backend without writing.
- **Apply**: all-or-nothing writes with backup, read-back verification, and rollback on error.
- Memory backends: **Auto** (GPU DMA, falls back to DMAP if the GPU cannot be opened), **GPU DMA**, **DMAP** (CPU/direct map; refuses XO pages and works only on non-XO data or exempt-launched games).
- **XO exemption list** panel/API: reads the kernel exemption list (`0x20A4690`), shows the running game's SELF program id and whether it is listed, and lets you add/remove it. Add it while the game is open, then close and relaunch the game to have its code loaded non-XO; after that the DMAP backend can also scan/write `.text`.
- Refuses to write to execute-only pages until **Allow writing to execute-only (XO) pages** is checked (to avoid accidental tests).
- **GPU Selftest** with detailed diagnostics: verifies GPU visibility of the transfer/command buffers, logs VMID/root, alias leaf shift, old/new PTE values, physical address, ioctl results/retries, marker latency, and the first differing byte if a copy mismatches.
- **Game monitor** in the log: records when a game process appears/disappears, with PID, TitleID, version, executable, base and size.
- **Network recovery**: if the network becomes inactive under the listener (errno 163, e.g. rest mode/network restart), the server closes the dead socket, waits, and rebinds on the same port without spamming the log.
- Log files in `/data/CheatRunner-ng/cheatrunner.log` (rotated to `.1` above 2 MB) and in the dashboard.

### Supported XML format

The parser is adapted from `ps5upload` (GPLv3) and covers:

- `<TitleID><ID>…</ID></TitleID>` (case-insensitive match)
- `<Metadata Title Name Author Note AppVer AppElf ImageBase>`
- `<Line>`: `byte`, `bytes`, `bytes16`, `bytes32`, `bytes64`, `float32`, `float64`, `utf8`, `utf16`
- `mask`, `mask_*`, `mask_jump32`, `patchCall`, `mask_patchCall`
- `AppVer="mask"`/`"all"` and comma-separated lists
- Explicit `ImageBase` (PS4 default `0x400000`); `ImageBase="0x0"` means an offset from the module base
- Signed decimal or hex `Offset` (e.g. `+16`, `-4`, `0xf80`)

Patches that modify PS5 game `.text` typically use `mask` (pattern scan) and therefore need to read/write XO pages: this is the main use case for the GPU backend.

---

## Build

Requirements:

- WSL/Linux with `make`, `python3`, `clang`/`lld`;
- a **[ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk)** checkout updated with **14.42** support (`crt/kernel.c` must contain `case 0x14420000`, `KERNEL_ADDRESS_DMAP_BASE`, `kernel_proc_getpaddr`).
  - The old local SDK that stops at 13.60 **will not work**: on 14.42 the CRT exits with `-ENOSYS` before reaching `main`.
  - On this machine a build of `ps5-payload-dev/sdk` master with `crt1.o` rebuilt was used.
  - `tools/fetch-sdk-1442.sh` automates this: it downloads the prebuilt SDK v0.50 release, clones `ps5-payload-dev/sdk` master, rebuilds `crt1.o`, and installs it with the current `kernel.h`.

```sh
tools/fetch-sdk-1442.sh "$HOME/ps5-payload-sdk"
export PS5_PAYLOAD_SDK="$HOME/ps5-payload-sdk"
make            # -> build/CheatRunner-ng.elf
make test       # host self-test: parser + engine (synthetic + real XML when present)
make clean
```

Build tested successfully: `build/CheatRunner-ng.elf` (64-bit PIE x86-64 ELF, stripped).

### CI and releases

- `.github/workflows/ci.yml` runs on every push and pull request: host parser/engine tests against the real `ps-game-patch` XML files, dashboard JavaScript syntax check, and a full PS5 ELF build with the 14.42 SDK, uploading the ELF as an artifact.
- `.github/workflows/release.yml` runs on version tags (`v*`): runs the same tests, builds the ELF, writes its SHA-256, and publishes a GitHub Release with both files attached.

---

## Console usage

1. Make sure the jailbreak/elfldr is running (on 14.42 use `elfldr` v0.28+ or the one bundled with ElNino).
2. Copy the XML patches, for example:
   ```
   /data/CheatRunner-ng/patches/xml_prospero/<TITLEID>.xml
   ```
   You can copy the files from `ps-game-patch/patches/xml_prospero/` (6 files, 18 Metadata entries, 109 lines at the time of verification).
3. Send `build/CheatRunner-ng.elf` to elfldr (port 9021).
4. Open `http://<PS5-IP>:7422/` from a PC/phone (the port can be changed in `/data/CheatRunner-ng/config.ini` with `port=...`).
5. Launch the game, press **Refresh**, and verify the target information.
6. **First GPU validation**: press **GPU Selftest**. It runs 3 GPU read/write rounds on its own buffer through an alias PTE (it does not touch the game).
7. Pick a patch and press **Dry-run**: it verifies patterns and protections without writing.
8. Only after that, check **Allow writing to execute-only (XO) pages** and press **Apply**.

### Manual diagnostics

From the dashboard (*GPU Diagnostics* section) or via the API:

```sh
curl "http://PS5:7422/api/read?va=0x...&len=64"
curl -X POST "http://PS5:7422/api/write?va=0x...&hex=9090&allow_code=1"
```

Main endpoints:

| Method | Path | Description |
|---|---|---|
| GET | `/api/status` | FW, GPU state, running game |
| GET | `/api/patches` | List of XML patches compatible with the running game |
| POST | `/api/apply?file=...&meta=N&dry_run=0/1&allow_code=0/1&backend=auto|gpu|dmap` | Apply one `<Metadata>` entry |
| POST | `/api/selftest` | GPU DMA test on its own memory |
| GET | `/api/exempt` | Read the XO exemption list and the running game's SELF id/status |
| POST | `/api/exempt?action=add` or `action=remove` | Add the running game's SELF id (then close/relaunch the game) or remove it from the end of the list |
| GET | `/api/read?va=0x...&len=N` | GPU read of a game VA |
| POST | `/api/write?va=0x...&hex=...&allow_code=0/1&backend=auto|gpu|dmap` | Write + verification |
| GET | `/api/logs` | Latest log lines |

---

## Firmware 14.42 notes (statically verified)

- Kernel 14.42: `r231233/releases/14.42 Dec 10 2026 11:49:12`, build `J04049958`.
- Offsets unchanged compared with 14.22/14.23:
  - `pager_table`: `DATA_BASE + 0xE13E00`
  - `GPU_RECORDS`: `DATA_BASE + 0x2EFA570` (0x100-byte record per VMID; GPU root at `record+0x38`)
  - `xolist` (`auth sm sx`): `DATA_BASE + 0x20A4690` (u32 count, then u64 ids)
  - `VMSPACE_VMID`: `0x1EC`; `VMSPACE_VM_PMAP`: `0x2E8`; `PROC_P_VMSPACE`: `0x200`
  - `SHELLCORE_AUTHID`: `0x4801000000000013`
- GPU PTE: bit 0 `VALID`, bit 5 (`0x20`) READ, bit 6 (`0x40`) WRITE, bit 54 leaf, bit 56 "more" (8 KiB table at `+0x800`).
- In `vm_map_protect`, the kernel refuses `GPU_W` on pager-backed XO pages; CheatRunner-ng works around this by **never calling mprotect on the game page**, instead rewriting the leaf in its own GPU page table via `kernel_copyin` (the same technique ElNino uses for `security_flags`).
- It has not been publicly proven that the GPU can successfully write into a 14.42 game's XO `.text`: selftest and dry-run exist to validate the path safely before code writes. On a GPU timeout the PTE is left untouched and the payload reports `GPU fatal: restart the PS5`.

### Alternative: exemption list

The XO exemption list is still present and unchanged (`0x20A4690`). Adding the game SELF's program id **before launch** makes the kernel skip XO when loading; this can be a complementary strategy for games launched after adding the id. The dashboard/API reads the list and can add the running game's SELF id; close and relaunch the game afterwards. The removal is restricted to the last entry for safety (the kernel reads the list without taking the lock).

---

## Limitations and safety

- First version focused on **XML patches** and the **main module** (`eboot.bin` / `tllr-boot.bin`); `.prx`/`.sprx` modules are not yet supported as targets (module `AppElf` is refused).
- No persistent autoload or combined multi-patch selection: each `<Metadata>` entry is applied individually.
- GPU writes to XO `.text` are experimental: always run **GPU Selftest** and **Dry-run**; keep a console restart ready.
- Modifying GPU PTEs is delicate: an unexpected error can cause a kernel panic. The process always uses fresh GPU leaves (never reused) and restores the leaf after every transfer.
- It is not a jailbreak or exploit: it requires an already jailbroken console and an active loader.
- Back up your save files before using cheats.

---

## Layout

```
src/
  game_patch.c/h     PS-Game-Patch XML parser (from ps5upload, GPLv3)
  patch_engine.c/h   pattern resolution, conflicts, apply/rollback
  gpu_dma.c/h        GPU DMA via alias PTE + /dev/gc (14.42)
  mem_backend.c/h    process PTE inspection and DMAP fallback (refuses XO pages)
  xolist.c/h         XO exemption list read/add/remove + SELF program id parser
  target.c/h         game, PID, module, version detection
  web.c/h            HTTP server + JSON API
  cr_log.c/h         console/file/tail logging
  main.c
web/index.html       dashboard
tools/gen_web.py     embed dashboard
tools/fetch-sdk-1442.sh  build a 14.42-capable payload SDK
tools/selftest.c     host self-test
.github/workflows/   CI (push/PR) and release (v* tags)
```

## Credits and license

- XML parser adapted from [phantomptr/ps5upload](https://github.com/phantomptr/ps5upload) (`payload/src/game_patch.c`).
- GPU DMA research: [BreadJS/elnino](https://github.com/BreadJS/elnino), [cragson/ps5-hen](https://github.com/cragson/ps5-hen), [EchoStretch/ps5-app-dumper](https://github.com/EchoStretch/ps5-app-dumper) (`gpuwalk.h`, `gpuall.c`).
- Patch format: [illusionyy/ps-game-patch](https://github.com/illusionyy/ps-game-patch).
- Project distributed under **GNU GPL v3.0** (see `LICENSE`).
