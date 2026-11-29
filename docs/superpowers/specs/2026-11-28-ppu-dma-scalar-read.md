# Marked-line PPU scalar read serialization

Cell Broadband Engine Architecture v1.02, section3.3, page42 defines aligned
cache-line DMA accesses as single-copy atomic. The existing first-word-last
publication order is a narrower FIFO guarantee: it cannot prevent scalar readers
from seeing a later part of an in-progress line copy.

This change serializes out-of-line PPU scalar reads touching an already marked
128-byte line against the existing corresponding writer ownership. Default
coherence uses its global lock; a TLS ownership indicator avoids reacquisition
inside a caller-owned host section. Version coherence takes each line's existing
ownership and releases unchanged, unless that same thread already owns it through
a host section. Unaligned cross-line reads copy one piece at a time, not a promised
atomic multi-line snapshot. Naturally aligned scalar/quadword widths1/2/4/8/16 never cross.

A standalone `spu_ppu_read.h` supplies an acquire bitmap predicate and copy API;
only loader/coherency include it. The copy API accepts1..16 bytes, so an
aligned quadword is copied under one ownership acquisition, not two64-bit reads. Unmarked scalar reads retain their direct fast
copy. Reads do not mark memory, notify, change epochs or break reservations.

Scope is explicitly bounded: a reader that selected the unmarked path before a
line's first reservation mark can overlap that first publication. This is not an
all-read/all-writer proof. Generated/HLE inline loads and raw pointer reads bypass
the loader; adoption must separately bind any inline transform to the helper.
No context/common header or generated output changes are part of this SDK fix.

Primary source: https://www.cresco.enea.it/LA1/cresco_sp14_ylichron/CBE-docs/CBEA_v1.02_11Oct2007_pub.pdf
