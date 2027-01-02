# Older history is compressed without losing detail

A **Tick** costs about 1.4 KB in `sentinel.db`, so the default 2 GiB cap holds roughly 17 days of continuous recording, short of the 30 days Sentinel means to keep. The owner will keep recent ticks as they are and pack older ones into losslessly compressed blocks of about 5 minutes. Every tick is treated alike, whether or not it belongs to an **Anomaly episode**: an episode is only what fixed thresholds caught, and the user must also be able to investigate moments Sentinel did not flag.

Blocks use XPRESS Huffman from Windows' own Compression API, and the most recent hour stays unpacked.

Prototypes on real history, about 9,700 ticks for the first two rows and 11,600 for the third, gave:

| Layout | Bytes per tick | Days in 2 GiB |
| --- | --- | --- |
| Current layout, freshly packed | 1,093 | 23 |
| Process group names stored once, retry identities removed | 628 | 40 |
| Compressed 5-minute blocks | 124 | 200 |

Blocks unpacked to bit-for-bit identical data. Packing one took about 1 ms, and swapping it for its ticks typically 6 ms, 50 ms at worst. On 24 hours made by repeating those ticks, ranking process groups took about 155 ms from blocks against 500 ms from rows. If every value changed unpredictably, a tick would take about 255 bytes.

## Considered Options

- **Keep full detail only around episodes.** Simpler to store, but detail discarded elsewhere cannot be recovered, and compression saves most of the space without that loss.
- **Only store process group names once.** Less work for reads, but saves less than half.
- **MSZIP or LZMS instead of XPRESS Huffman.** 8 to 13% smaller on real data, but at least 20 times slower to pack.
- **Hour-long blocks.** About 7% smaller, but a pack takes over ten times as long.
- **Raise the default cap.** Needs no new format, but spends the user's disk instead.
- **Pack on a separate thread.** A slow disk could then not hold up a sampling pass directly, but packing would compete with saves for the database's write lock.

## Consequences

Every reader of ticks, including `sentinel archive`, must read both forms and give the same answers from either. Packing gives way to sampling passes, saves and a clean stop. Deleting a packed tick's row must not delete its anomalies, and its id must survive, because `sentinel archive` uses it to avoid duplicates. An older Sentinel does not see packed history and gives no warning.

Packing runs on the sampling thread, between passes, a little at a time. It stops early when its time is up, but commits, and moving what was written from the write-ahead log into the database, cannot be cut short. So packing must not cause a **Sampling delay** on an ordinary disk, while on a very slow one a delay is accepted as unlikely but possible. This was first written as "must never delay a sampling pass or a save", which no write on that thread can guarantee.

Clients, including the MCP adapter, are unaffected: they ask the owner (ADR 0003) and never see blocks. Ranking process groups over 30 days would still mean unpacking millions of ticks, an estimated 4 to 5 seconds, so a **History summary** serves long ranges.

The size cap deletes ticks, not what explains them. Summaries, anomalies and **Monitoring gaps** are small, so they stay for 30 days, and go for space only when no tick but the latest is left: first the oldest summaries, then the oldest anomalies, and gaps never. Ticks are summarized in the same transaction that deletes them, so nothing can come between the two. If they cannot be summarized they stay, with one exception: a save that finds the database full deletes them without a summary, because new history comes before old. A block that cannot be read has no ticks to summarize, and goes in its turn with only the summaries saved with it. A summary left by deleted ticks belongs to no block and is the only one of its 5 minutes: if more ticks of these are deleted later, they are added to it. Queries say where only such summaries are left, as they cannot answer for less than 5 minutes. They go on saying so of time whose summaries are gone too: the database notes the time from which ticks were deleted for space, and up to when some have no summary, and the gaps tell what of it was never recorded. Noting each stretch instead would take a row for every 5 minutes, which is what had to go.
