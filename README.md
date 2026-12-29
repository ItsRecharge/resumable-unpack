# resumable-unpack

An unpacker that can stop at any point and continue from its last save, by
saving the full decompressor state. Early prototype, tested only on Linux.

    make
    python3 pack.py FOLDER out.rsm
    ./unpack OUTDIR out.rsm [more.rsm ...]

- `--every MB`: how much output between saves (default 64)
- `--on-error ask|wait|quit`: what to do on a full disk or damaged archive

Run the same command again to continue. `make test` runs the interruption
tests; the full-disk test needs root and is skipped without it.

## Limits

- Opens only its own `.rsm` format, not FreeArc archives.
- `pack.py` reads all input into memory and finds duplicates only on 4 KiB
  boundaries.
- No license chosen yet for this project's own code. `lzma/` is from the
  LZMA SDK by Igor Pavlov (public domain).
