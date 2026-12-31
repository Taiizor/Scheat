# Security policy

## Supported versions

The latest release receives security fixes.

## Reporting a vulnerability

Please **do not open a public issue**. Use
[private vulnerability reporting](https://github.com/Taiizor/Scheat/security/advisories/new)
and include a file or a few lines of code that reproduce the problem. You will get an
answer within a week.

## What counts

Decompressing untrusted data is a normal use of Scheat. These are security bugs:

- memory errors, crashes or endless loops while decompressing any input;
- decompression that succeeds but returns something other than the original data;
- an archive that writes outside the destination directory;
- exceeding `max_output` or `max_memory`.

Good to know when you handle untrusted files:

- **Set limits.** A small file can legitimately expand to a gigabyte per frame. Every
  implementation offers an output limit and a memory limit.
- **Levels 6-9 are slow to decompress by design** (about 0.5-1 MB/s per core), so a
  service should also limit time or input size. A crafted archive can keep the decoder busy with
  up to 64 MiB plus 64 times the size of its content. The memory limit bounds this, too.
- **The checksum detects accidents, not attackers.** XXH64 is not cryptographic. Sign or
  encrypt archives if you need authenticity.

The C implementation is fuzzed continuously in CI with address and undefined behaviour
sanitizers; see [`c/fuzz`](c/fuzz).
