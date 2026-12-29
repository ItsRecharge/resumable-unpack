# resumable-unpack

An unpacker that can stop at any point and continue from its last save, by
saving the full decompressor state. Early prototype.

## Windows

`ResumableUnpack.exe` has a window: add or drop archives, choose a folder,
press Start. You can pause, stop, close it or lose power, then carry on by
starting the same archive into the same folder.
`unpack.exe` is the command-line version.

Both are single files for 64-bit Windows 7 or later with nothing to install.
To build them on Linux, install mingw-w64 and run `make windows`.

## Linux

    make
    ./unpack OUTDIR out.rsm [more.rsm ...]

## Making archives

    python3 pack.py FOLDER out.rsm

## Command-line options

- `--every MB`: how much output between saves (default 64)
- `--on-error ask|wait|quit`: what to do on a full disk or damaged archive
- `--overwrite`: replace files that already exist

Run the same command again to continue. Progress is kept in a `.resume`
folder inside the output folder, which you can delete once finished.

## Tests

`make test` runs the interruption tests. `make test-wine` runs them on the
Windows build using Wine. The full-disk test needs root on Linux and is
skipped otherwise.

## Limits

- Opens only its own `.rsm` format, not FreeArc archives.
- The Windows build has been tested only under Wine, not on real Windows.
- `pack.py` needs Python, reads all input into memory and finds duplicates
  only on 4 KiB boundaries.
- No license chosen yet for this project's own code. `lzma/` is from the
  LZMA SDK by Igor Pavlov (public domain).
