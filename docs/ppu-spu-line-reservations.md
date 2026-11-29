# Coherent PPU reservation tokens

New PPU lifts use runtime load-reserve and store-conditional entry points. Loads
capture the reserved word and its 128-byte line epoch under the SPU lock-line
lock. SPU PUTLLC commits and notifications use the same lock. A PUTLLC elsewhere
in the line therefore invalidates the PPU token even if its word is unchanged,
including writes that restore the original bytes. Every new SC consumes its token.

Regenerate PPU title and PRX lifts to enable this behavior. Old generated SC
entry points preserve their earlier value-CAS ABI; they do not acquire line
tokens. No context layout change is required. PPU_RESV_OFF remains a diagnostic
override, not an architectural mode.

This change closes the unconditional SPU PUTLLC publication race. It does not
claim complete architectural coverage for every writer: the pre-existing bitmap
fast path has a first-reservation publication window, and inline ppu_memory.h
LL/SC helpers retain their old behavior. Those require separate changes and
regressions.

## Raw generated stores

The byte-reversed (stwbrx, sthbrx, stdbrx), vector (stvx, stvxl), vector-element
(stvebx, stvehx, stvewx), unaligned-vector (stvlx, stvrx) and dcbz forms store
in guest byte order without the vm_write* accessors. They used to write guest
memory directly, so on a line an SPU had reserved they neither ended the
reservation nor moved the line's version count: the SPU's PUTLLC could commit
over the PPU's bytes. Their header helpers now test the coherency bitmap at both
ends of the span and, on a marked line, call the runtime's vm_write_raw, which
commits each 128-byte piece through the same path as an ordinary guest store.
An unmarked line keeps the inline store; until the first SPU reservation the
test is one relaxed load. Regenerate PPU lifts to pick this up; the generated
code then needs the runtime's vm_write_raw, g_spu_coh_bitmap and
g_spu_coh_armed, which every runtime build already links.

Run tools/test_ppu_spu_line_reservation.py for real lifted instructions linked to
actual loader/coherence sources. It covers separate-worker publication, same-line
ABA, retry, unrelated lines, both widths, token consumption, context/address
mismatch, missing tokens, guest address zero, and mixed old/new entry points.
tools/test_ppu_raw_store_coherence.py covers the raw store forms under both
coherence schemes: same-byte stores, data placement, a span that only ends on a
reserved line, and unmarked lines that keep the inline path.
