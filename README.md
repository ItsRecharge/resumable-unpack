# resumable-unpack

An unpacker that can stop at any point and continue from its last save, by
saving the full decompressor state. Early prototype.

It opens FreeArc archives (`.arc`, or `.bin` files in that format) and its own
`.rsm` format.

## Windows

`ResumableUnpack.exe` has a window: add or drop archives, choose a folder,
press Start. You can pause, stop, close it or lose power, then carry on by
starting the same archive into the same folder.
`unpack.exe` is the command-line version.

Both are single files for 64-bit Windows 7 or later with nothing to install.
To build them on Linux, install mingw-w64 and run `make windows`.

## Linux

    make
    ./unpack OUTDIR ARCHIVE [more archives ...]

## FreeArc support

| Works, with full save and resume | Not yet |
|---|---|
| `storing`, `lzma`, `ppmd`, `dict`, `lzp`, `rep`, `delta`, `exe`, in any combination | `tor`, `grzip`, `mm`, `tta`, `4x4`, `srep`, encryption, `ppmd` in mode `r2` |

If an archive needs something unsupported, you are told what before anything
is unpacked, and can choose to unpack the rest. Programs that an archive's
configuration refers to are never run.

FreeArc does not checksum its compressed data, so damage is found only after
unpacking a file. After you replace the archive, work continues from the last
save, or from the start of that solid block if the save was affected.

File times, comments and recovery records are ignored. Expect to need disk
space for two saves while unpacking, each about as large as the LZMA
dictionary. For `ppmd` it can be up to the memory size in the method, such as
384 MB for `ppmd:16:384mb`, if the files are large enough to fill it. That much
memory is needed as well.

## Making .rsm archives

    python3 pack.py FOLDER out.rsm

## Command-line options

- `--every MB`: how much output between saves (default: automatic, at most
  about 5% of the time)
- `--on-error ask|wait|quit`: what to do on a full disk or damaged archive
- `--overwrite`: replace files that already exist
- `--skip-unsupported`: unpack what can be unpacked

Run the same command again to continue. Progress is kept in a `.resume`
folder inside the output folder, which you can delete once finished.

## Tests

`make test` runs the interruption tests. `make test-wine` runs them on the
Windows build using Wine. The full-disk test needs root on Linux and is
skipped otherwise. `tests/test_gui.py` drives the window, on Windows only.

Every push is tested on GitHub, on Linux and on real Windows. The Windows
programs it built can be downloaded from that run's page.

## Limits

- `pack.py` needs Python, reads all input into memory and finds duplicates
  only on 4 KiB boundaries.
- No license chosen yet for this project's own code. `lzma/` and
  `tests/encode/Ppmd8Enc.c` are from the LZMA SDK and 7-Zip by Igor Pavlov
  (public domain).
