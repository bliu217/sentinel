# Older history is compressed without losing detail

A **Tick** costs about 1.4 KB in `sentinel.db`, so the default 2 GiB cap holds roughly 17 days of continuous recording, short of the 30 days Sentinel means to keep. The owner will keep recent ticks as they are and pack older ones into losslessly compressed blocks of about 5 minutes. Every tick is treated alike, whether or not it belongs to an **Anomaly episode**: an episode is only what fixed thresholds caught, and the user must also be able to investigate moments Sentinel did not flag.

A rough prototype on about 9,700 real ticks, under three hours of history, gave:

| Layout | Bytes per tick | Days in 2 GiB |
| --- | --- | --- |
| Current layout, freshly packed | 1,093 | 23 |
| Process group names stored once, retry identities removed | 628 | 40 |
| Compressed 5-minute blocks | 90 | 275 |

It did not test unpacking or measure CPU cost. Those must be checked on a longer history before the block format is settled.

## Considered Options

- **Keep full detail only around episodes.** Simpler to store, but detail discarded elsewhere cannot be recovered, and compression saves most of the space without that loss.
- **Only store process group names once.** Less work for reads, but saves less than half.
- **Raise the default cap.** Needs no new format, but spends the user's disk instead.

## Consequences

Every reader of ticks, including `sentinel archive`, must read both forms and give the same answers from either. Packing must never delay a sampling pass or a save. Ranking process groups over several days would still mean unpacking hundreds of thousands of ticks, so a **History summary** serves long ranges.
