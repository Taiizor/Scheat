Inputs for single tests; see where the tests use them.

- `nested.gz`: written by `generate.py`
- `oversized`, `slow_gif`, `slow_jpeg`, `evil_paths` (`.scheat`): crafted, must be refused
- `copies.scheat`: valid, 200 KB of short copies in layer 5. Normal encoders use that layer only for
  more than 1 MB of data; this file is from the fuzzing build, which has smaller groups.
- `sorted.scheat`, `sorted_small.scheat`: valid, `english.txt` and its first 20001 bytes as sorted text, which normal
  encoders use from 2 MB on; from the fuzzing build, too. In the small one, all eight places of section 9 in
  FORMAT.md are the same.
