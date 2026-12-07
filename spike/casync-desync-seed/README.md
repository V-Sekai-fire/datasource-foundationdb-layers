# Spike: the casync chunker seeded as desync seeds it (datasource-foundationdb#97)

The question: does the fork's chunker (`contrib/fz/src/casync`, restored in #25) cut where desync cuts?
The reference is the hidama spec's programs corpus (`hidama-fdb/domain/spec/corpus/store-programs-v1.txt`
in hidama-netphysd at 025834d). Its chunk sizes come from `Casync.lean` `cutLength`, which is checked
against `desync make -m 4:16:48` (hidama-fdb#189).

Run: `python3 -I extract.py` (with the corpus as `corpus.txt`) writes the two content-defined blobs, then
`g++ -O2 -std=c++17 cuts.cpp -lcrypto -o cuts && ./cuts large.bin prefix.bin`.
min / avg / max = 4096 / 16384 / 49152; discriminator 12318.

| Blob | Chunk end offsets |
|---|---|
| large, 120000 bytes, corpus (desync) | 27695 38929 48579 68635 86867 96446 101556 120000 |
| large, seeded over the window before the minimum (this spike) | 27695 38929 48579 68635 86867 96446 101556 120000 |
| large, zeroed window (the fork today) | 21812 70964 97237 101587 107241 120000 |
| prefix, 49153 bytes, corpus (desync) | 27695 38929 48579 49153 |
| prefix, seeded (this spike) | 27695 38929 48579 49153 |
| prefix, zeroed window (the fork today) | 21812 49153 |

Result: the seeded chunker matches the corpus on both blobs; the zeroed window does not, so it can serve as
the planted control. Not covered: no corpus chunk is cut exactly at the minimum (4096), so the at-minimum
branch of the seed has no reference case yet.
