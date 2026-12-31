Inputs for single tests; see where the tests use them.

- `nested.gz`: written by `generate.py`
- `oversized`, `slow_gif`, `slow_jpeg`, `evil_paths` (`.scheat`): crafted, must be refused
- `copies.scheat`: valid, 200 KB of short copies in layer 5. Normal encoders use that layer only for
  more than 1 MB of data; this file is from the fuzzing build, which has smaller groups.
