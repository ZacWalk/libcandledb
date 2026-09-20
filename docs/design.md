# libcandledb design

libcandledb keeps records keyed by `(symbol, time, seq)` in one file of 64 KiB pages: for each symbol, a skip list
over a chain of leaf pages sorted by `(time, seq)`. Handles in one process or several share the file through the
host's lock - readers shared, one writer exclusive - and a commit ends by writing one of two checksummed meta pages.
This document says how the store is built, what it promises, and why. [api.md](api.md) lists the calls, and
[include/candledb.h](../include/candledb.h) holds their contracts. The workspace's rules are dd's - the
[C rules](../../dd/docs/c.md), [memory](../../dd/docs/memory.md), [threads](../../dd/docs/threads.md),
[dd.h](../../dd/docs/dd-h.md) and [testing](../../dd/docs/testing.md) - and are not repeated here.

## The parts

| File | What it holds |
| --- | --- |
| [include/candledb.h](../include/candledb.h) | The public API: the store, batches, scans, the host table, constants |
| [include/candledb_os.h](../include/candledb_os.h) | `cdb_os_host` and `cdb_os_remove`: the operating system's host |
| [src/candledb.c](../src/candledb.c) | The engine: the format, cache, transactions, index, leaves, scans and checks |
| [src/cdb_base.h](../src/cdb_base.h) | Private: `CDB_CHECK`, the CRC-32C entry points, the audit hook, the test hooks |
| [src/cdb_base.c](../src/cdb_base.c) | `cdb_trap`, and the table-driven CRC-32C that is the reference |
| `src/cdb_crc_sse42.c`, `src/cdb_cpu_x64.c` | On x64: CRC-32C by the SSE4.2 instruction, and the CPUID check for it |
| `src/cdb_crc_portable.c` | Elsewhere: no instruction, so the table serves |
| `src/cdb_audit_on.c`, `src/cdb_audit_off.c` | The audit hook: the structural audit, or nothing |
| `src/cdb_os_win.c`, `src/cdb_os_posix.c` | The operating system's host: Win32, or POSIX |
| [tests/cdb_test.h](../tests/cdb_test.h) | The tests' in-memory file system, its fault injection, and the fixtures |
| [examples/quickstart.c](../examples/quickstart.c) | A store on the operating system's host: write, read, scan |

CMake builds the engine as `candledb` (`libcandledb::candledb`) and the host as `candledb_os`
(`libcandledb::candledb_os`), a target of its own: the engine never links it. With the tests it builds the engine a
second time as `candledb_audit`, whose every mutating call ends in the structural audit (`cdb_debug_check`), so a
leaked pin fails the call that leaked it. The target processor chooses the checksum files: on x64, only
`cdb_crc_sse42.c` is compiled for SSE4.2, and a store asks `cdb_cpu_x64.c` once, as it opens, whether to use it. Both
paths must agree bit for bit, or a file written on one machine is unreadable on another.

## Data

The engine makes no file-system call and calls no allocator of its own. It reaches the file through the `cdb_host` the
caller fills, and takes memory only from blocks and allocators the caller passes
([memory](../../dd/docs/memory.md#instances-one-block)).

- **The store** is one block: the handle, the page cache (`cache_pages` pages of 64 KiB, at least
  `CDB_MIN_CACHE_PAGES`), its slots, a hash table of page ids, the flush order, one scratch page for compaction,
  formatting and backup, and one page for the undo journal's directory. `cdb_db_size` sizes it, `cdb_db_init` lays it
  out in the caller's memory, and `cdb_db_create` and `cdb_db_destroy` take it from an allocator and give it back.
- **A batch** is one block of entries and bytes (64 and 4096 when its config says 0). Made without an allocator, it
  refuses an entry past its block with `DD_LIMIT`; with one, it grows through it. `cdb_batch_clear` keeps the growth
  and `cdb_batch_free` gives it back.
- **An iterator** is one block: its chunk buffer, and for a merged scan a cursor and a heap slot for each symbol.
- **Results** land in the caller's memory ([results](../../dd/docs/memory.md#results)): a looked-up value in the
  caller's slice, or `DD_TOO_SMALL` with the length it needs; `cdb_read_range`'s records and `cdb_list_symbols`'s ids
  in the caller's slices, an empty slice counting them. A scanned record's value points into the iterator's chunk
  until the iterator's next call.
- **The host** `candledb_os` takes each open file's state and a path's system form from `cdb_os.alloc`; the `cdb_os`
  must outlive every store and iterator using it, and must not move.

## Threads

A `cdb_db` belongs to one thread at a time: the engine takes no lock of its own in memory and keeps no mutable global
state ([threads](../../dd/docs/threads.md#locks)). Any number of handles, in one process or several, share a file
through the host's lock, which waits until it is held:

- **A read** takes the shared lock, rereads the meta pages, answers, and unlocks.
- **A write** takes the exclusive lock for the whole transaction, so no handle reads a commit half made.
- **A blocking scan** keeps the shared lock from `cdb_iter_init` to `cdb_iter_close`: a stable view, while writers
  wait. A nonblocking scan takes the lock for each chunk instead.
- **On one handle**, reads made while its blocking scan is open count inside the scan's lock, and a write is refused
  with `DD_ACCESS_DENIED` rather than waiting on itself.
- **An iterator borrows its store**: the store does not track its iterators, so close every one first.
- **`cdb_wait_for_txn`** polls the commit counter, sleeping through the host's `sleep_ms` for 1, 2, 4 and then 5 ms.

## The file

The file is an array of 64 KiB pages, each ending in a CRC-32C of the bytes before it. Its structures are written in
the processor's byte order, and the format is little-endian, so the library runs only on little-endian processors:
`cdb_db_init` refuses another with `DD_UNSUPPORTED`. `_Static_assert`s in `candledb.c` pin every layout.

| Pages | What they hold |
| --- | --- |
| 0 and 1 | The meta pages A and B |
| 2 to 17 | The symbol directory: 65520 slots of 16 bytes, a symbol and its root page |
| 18 on | Root, node, leaf and free-list pages, where the allocator put them |

A meta page holds the magic, the commit's `txn_id`, the extent (`total_pages`: every page the commit can reach lies
below it), the free list's head, the symbol count, a legacy epoch still bumped for v7 compatibility, and the user
metadata: up to 4096 bytes of `[u16 klen][u16 vlen][key][value]`, from byte 44. The newer valid meta is the store;
the other is the one before it.

Free pages are a chain of free-list pages, each holding up to 16379 page ids. A page comes from the list first, the
last freed first, and otherwise from the end of the file, up to page `0xFFFFFFFE`; an empty list page is itself handed
out. Freed pages return to the list, and the file never shrinks.

**Compatibility.** `CDB_FORMAT_VERSION` is 7, and the low byte of `CDB_MAGIC`, the first eight bytes of a meta page,
is the format version. A file of another format has no valid meta page and is refused with `DD_MALFORMED`, unchanged:
there is no migration. A change to any layout bumps both, and the old files stay unreadable.

## Symbols, skip lists and leaves

- **The directory** places a symbol at `mix64(symbol) % 65520` and probes linearly across its 16 pages, wrapping. A
  dropped symbol leaves a tombstone (root `0xFFFFFFFF`), because clearing its slot would cut the probe chain of every
  symbol that collided with it. A new symbol takes the first tombstone on its chain, else the empty slot that ends
  it, so a dropped symbol's slot is used again; only a directory whose every slot holds a live symbol refuses a new
  symbol with `DD_LIMIT`.
- **A root page**, one for each symbol, holds its time bounds, record and leaf counts, first and last leaf, record
  size (0 for variable width), and its skip list's head: 16 forward links, the tallest level in use, the random state
  and the node page being filled.
- **The skip list indexes leaves**, not records: one node for each leaf, keyed by the leaf's first `(time, seq)`, its
  tower 1 to 16 levels high, each level with probability 1/2 from the root's random state, seeded from the symbol. A
  node page holds a 16-byte header and up to 442 nodes of 148 bytes. A node ref is the page in its high 40 bits and
  the 1-based slot in its low 24; 0 is nil. Node slots are never reused: an unlinked node keeps its slot. A symbol's
  node pages are chained from its root, so a drop can free them.
- **Leaves** are linked both ways in key order, each with a 64-byte header. A variable-width leaf has 20-byte slots
  (time, seq, offset, length) growing up from the header and values growing down from the checksum. A fixed-width
  leaf, for a symbol given a record size by `cdb_symbol_define`, has three columns - times, seqs, payloads - and no
  slots, so `cdb_read_range` copies a leaf's payloads at once. A fixed row is 12 bytes and the record, and a leaf holds
  at least 4 rows, which is what bounds `CDB_MAX_RECORD_SIZE`.
- **Nodes and slots are packed**, so they are read and written field by field (`get_u64` and its kin); the aligned
  structures are read in place.

## Writes and transactions

Every call that changes the store - `cdb_write`, `cdb_symbol_define`, `cdb_truncate_before`, `cdb_delete_range` and
`cdb_symbol_drop` - is one transaction. `write_begin` takes the exclusive lock, rereads the meta pages and opens the
transaction, and holds nothing if it fails. The work changes pages in the cache. Then exactly one ending runs:
`write_done` commits and unlocks, `write_failed` rolls back and unlocks, and `write_nothing` unlocks when nothing
changed. Any failure rolls the whole call back: a batch holding one duplicate key fails with `DD_EXISTS`, and the
store is unchanged.

- **A batch is sorted first**: data by `(symbol, time, seq)`, then the metadata, ties in the order added. The
  directory is searched once for each symbol, and entries for one key apply in the order they were added.
- **Inserts try the last leaf first**: ingest is overwhelmingly sorted. An insert past the end of a full last leaf
  starts a new leaf, so sorted ingest fills leaves completely; an insert into a full leaf elsewhere repacks it and the
  new record by bytes into at most three leaves (`leaf_repack_put`).
- **Deletes compact their leaf.** A leaf left empty is unlinked from its chain and its index, and its page freed;
  when a leaf's first key changes, its node is rekeyed (`leaf_rekey`). If compaction or a page read fails before
  commit, the entire deletion or truncation rolls back.
- **`cdb_symbol_drop`** frees the symbol's leaves, node pages and root, and leaves a tombstone.

## The page cache

The cache is the store's `cache_pages` slots, found through its hash table of page ids. `page_pin` holds a data page,
`symdir_pin` holds a directory page, and `page_pin_zero` holds a page about to be laid out. A changed page is marked
with `page_dirty`, and its bytes are valid only until `page_unpin`. A miss reads the page through the host and checks
its CRC. A mismatch, a page id at or past the extent, or a data link into the reserved pages is `DD_MALFORMED`.

A clock hand, going round the slots in turn and keeping no record of use, chooses a victim: first a slot that is
empty or holds a clean, unpinned page; failing that, a dirty page that is fresh - allocated by this transaction past
the last commit's extent - which is written early, or "spilled", and counted in `cdb_stats.cache_spills`. With
neither, the call fails with `DD_LIMIT`. So a transaction may write far more new pages than the cache holds, but every
existing page it changes stays in the cache until the commit.

**Why only fresh pages spill.** Writing a changed existing page before the commit would destroy, in the file, the copy
that a rollback, or a reader on the older meta, still needs. A fresh page lies past the extent the last commit
published, so nothing reaches it until a meta naming it is written: a rollback forgets it, and so does a crash.

At commit, `cache_flush` writes the dirty pages in page order, so the storage sees sequential writes it can
coalesce. When another handle has committed, the next call drops this handle's clean, unpinned pages, which the other
writer may have rewritten; while nothing commits, the cache is kept from call to call.

## Durability and crash safety

A synced commit is all or nothing: after a crash, a power cut or an I/O failure at any point of it, the store holds the
commit before or this one, whole, its user metadata with it. That needs storage which keeps what it flushed.

`txn_commit` works in this order:

1. Write the pages allocated past the last commit's extent, and the **undo journal**: a copy of every existing page the
   commit changes, as the last commit left it. Flush.
2. Write the changed pages in place. Flush.
3. Write the inactive meta - the new `txn_id`, extent, free list and user metadata. Flush, and make it the active one.

A commit that changes no existing page has no journal and no second flush. The meta pages are never cached. On open, and
before every call, the store reads both metas and takes the valid one with the higher `txn_id` (A on a tie); a valid
meta has the magic and its checksum.

**The journal** lies at the end of the file, past the new extent: the page images, then directory pages (`undo_page`)
that name each image's page and check it, the last of them the last page of the file. It names the meta it returns to by
`txn_id` and checksum, so it is pending only while that meta is the active one, and the commit's own meta retires it.
Nothing is changed in place until the journal is flushed, so one that is torn or incomplete is ignored. The area is
reused, and a file is larger than its extent by the most a commit has needed.

**An image is checked by `undo_check`, not a CRC of the page.** A page ends with its own CRC, and a CRC run over data
and then its CRC is the same for every sound page: an older journal's image left in the same place would pass.

**Recovery.** The next writer, or a writable open, copies the images back, flushes, and then retires the journal;
stopped partway, it is done again. A read-only handle changes nothing: `io_read` takes each such page from the journal
instead.

| The commit stops | The next open finds |
| --- | --- |
| Before it starts, after spills | The previous commit, whole; the spilled pages lie past its extent |
| While writing the new pages and the journal | The previous commit, whole; nothing it uses has changed |
| After the first flush, before the meta is whole | The previous commit, whole, through the journal; a torn meta fails its CRC |
| After the meta, before the last flush | The new commit or the previous one, whole, as the storage kept the meta |
| After the last flush | The new commit, whole |

A handle that stays open reads the same once it next takes the lock. A commit that fails once started drops the handle's
whole cache, which may not match the file, and rereads the metas and the journal; it holds one commit whole. When the
meta's own write or flush failed, the handle's next write first writes and flushes the active meta again, since the
journal's space cannot be reused until that is settled. A failure before the commit drops only the transaction's changed
and fresh pages.

- **The checksums** turn a torn or damaged page into `DD_MALFORMED` on the read that meets it, never a wrong answer.
- **The extent** must fit the file: a file shorter than its active meta's extent is refused with `DD_MALFORMED`.
- **Formatting is restartable.** `db_format_fresh` writes the 16 directory pages, then meta A, then meta B, then
  flushes. A writable open formats a missing or empty file, and formats again a file that an interrupted format left:
  at most 18 pages, all bodies zero, the meta checksums 0 and the first directory page's checksum that of a zero
  body. Any other file without a valid meta is `DD_MALFORMED` and unchanged, a file of zeros included.

### What v7 cannot recover

- **`CDB_WRITE_NOSYNC`** writes no journal and flushes nothing. The process dying partway leaves the previous meta over
  a mix of old and new pages, and a power cut before the next `cdb_sync` can lose commits or damage the file, as the
  storage may keep the writes in any order.
- **A failed last flush, then another handle.** The call reports the failure, and the file holds the new commit or the
  previous one. The handle that failed settles it before writing again; a handle opened after, or another process, takes
  the meta it reads as durable, and a power cut during its next commit could then find neither whole.
- **A build without the journal.** The format is still v7, and an older build opens a file with a journal pending
  without seeing it: it reads the mix, and a commit on top makes the mix permanent. Open the file with this build first.
- **`cdb_sync`** flushes completed writes under the exclusive lock; it repairs nothing.

After any of these, restore a copy from `cdb_backup` or rebuild from the source before trusting the data or a cursor.

## Scans

A scan names its symbols, a closed range `[time_lo, time_hi]`, and flags. Without `CDB_SCAN_MERGE` it lists exactly
one symbol; with it, any number, as one stream in `(time, seq, symbol)` order through a min-heap of cursors, and a
symbol listed twice is scanned twice. `CDB_SCAN_REVERSE` runs newest to oldest, for single-symbol scans only.

Records are copied out of the leaves a chunk at a time - until it holds 1024 records or 256 KiB - and `cdb_iter_next`
and `cdb_iter_next_batch` hand them out from the chunk. A blocking scan holds the shared lock throughout. A nonblocking
scan takes the lock for each chunk, and when the commit counter has moved, it descends again from just past the last
key it gave (a merge from the last `(time, seq, symbol)`), so it reads what is committed rather than a stable view.

`cdb_iter_init` fails only on the scan itself (its range, symbols and flags), its block, or taking the lock and
rereading the metas. A page or I/O failure met while positioning or reading stops the iterator instead, and
`cdb_iter_status` says why it stopped (`DD_OK` at the end of the range). A merge stops as soon as any input fails; it
does not fill the rest of its chunk from the other inputs. `cdb_iter_seek` repositions a single-symbol scan and
clears its status. A target before the range's start in the scan's direction is clamped to that start, so the walk
never yields a record outside the range; a target past the far end yields nothing.

## The host

The engine reaches the file only through `cdb_host` - open, close, lock, unlock, an optional publish, an optional
`os_error`, and `sleep_ms` - and through the `dd_file_reader` and `dd_file_writer` that open fills: positional reads
and writes, a size, and a flush that may be null where nothing needs flushing. The file never shrinks, so the
writer's `resize` is never called. The tests fill one from memory; `candledb_os` fills one from the operating system.

| | Windows (`cdb_os_win.c`) | POSIX (`cdb_os_posix.c`) |
| --- | --- | --- |
| Paths | UTF-8 to UTF-16; a path that is not valid UTF-8 goes to the ANSI API | UTF-8 bytes, as they are |
| Lock | `LockFileEx` on one byte at 1 TiB | `F_OFD_SETLKW` on one byte at 1 TiB, else `flock` |
| Flush | `FlushFileBuffers` | `fdatasync`; `fsync` on Apple |
| Backup stage | `copy.cdb` in a new folder `.candledb-<pid>-<n>` | A new file `.candledb-<pid>-<n>.tmp`, mode 0600 |
| Publish | `MoveFileEx` with write-through, never replacing | `link()`, so the file system needs hard links |

Both hosts lock per handle, so two handles in one process contend as two processes do. Every process on one file must
use the same lock protocol. A path holding a NUL is `DD_INVALID_ARGUMENT`, and opening a path that names a folder is
`DD_IS_DIRECTORY` on both hosts. A backup is staged in the destination's folder, so publishing it is a rename or a link
within one file system, not a copy. On Windows the stage is a folder of its own so that not even a short-name alias
exposes the staged file at the final path; on POSIX the directory is not flushed after publishing.

**Backups.** `cdb_backup` takes the shared lock, opens a stage (`CDB_OPEN_STAGE`), copies the committed extent raw,
through a pending journal if there is one, flushes it, unlocks, and then publishes it at the path, which must not exist:
an existing entry is `DD_EXISTS`, and the destination is not changed. A host without `publish` gives `DD_UNSUPPORTED`. A
failure leaves no copy, and commits after the copy do not reach it. The backup does not verify the source; run
`cdb_verify` for that.

## Errors

Errors follow [the C rules](../../dd/docs/c.md#errors-and-checks): a call returns a `dd_status` and fills the caller's
`dd_error`.

- **Note, then finish.** A failure is recorded where it happens (`note`: the status, words, the page and the host's
  system code) and the public call's `finish` copies it into the caller's `dd_error`; a failure that recorded nothing,
  such as a missing key, gets its status's name. `cdb_db_last_error` gives the whole `cdb_diagnostic`.
- **The file is input.** Every link, count and length read from a page is checked before use, and a bad one is
  `DD_MALFORMED` with the page named.
- **`CDB_CHECK` is for bugs.** A broken invariant calls `cdb_trap`, which reports to stderr and aborts; malformed input
  never reaches it.
- **Open checks the metas and the extent; `cdb_verify` checks the rest**: leaf chains, ordering, counters, the index
  and the free list, under the shared lock. It returns `DD_MALFORMED` when it finds errors, and its report keeps the
  first. `cdb_stats_get` takes no lock and walks the free list as best it can.
- **Every data page has one owner**: a root, a leaf, a node page of one symbol, or the free list. `cdb_verify` maps
  ownership at two bits a page in cache slots it borrows for the walk, so a page claimed twice or by nothing is an
  error. When the map cannot cover the file at once, it walks the file again for each further window. Pinned and dirty
  slots are never borrowed; when the last slot is one of them, the file has data pages, and nothing can be lent, verify
  returns `DD_LIMIT` rather than check no owner and pass. The index is
  checked in step with the leaf chain: each leaf's node is the next at level 0 and at every level below its height,
  names that leaf and its first key, lies in one of the symbol's node pages, and no level holds a node past the last
  leaf. Each directory slot must be the one a lookup reaches, and no two values in a leaf may overlap.
- **Mutations check the links they follow before changing anything**: an unlink checks the neighbours' back-links and
  that the node is the one its predecessors reach, and a drop checks every page it frees belongs to the symbol. A
  mismatch is `DD_MALFORMED`, with the file unchanged.

## Tests

The suites run in memory, on `cdb_mem_fs` ([tests/cdb_test.h](../tests/cdb_test.h)): up to 8 files and 16 handles, a
lock that never waits (a lock that would wait is `DD_TIMEOUT` and a counted conflict), and helpers that flip a bit, cut
a file, or count the locks held. `cdb_mem_fs_fault` fails the nth call of one kind - size, read, write, flush, lock or
publish. `cdb_mem_fs_kill` ends the process at its nth write or flush, and `cdb_mem_fs_crash` cuts the power: each write
since the last flush is kept, lost or torn as a seed chooses. A `cdb_fixture` opens a store on it, and every allocation
comes from the test's tally, so a leak fails the test ([allocation](../../dd/docs/testing.md#allocation)). Only the `os`
suite makes real files, in its test's folder. What the crash and durability tests prove:

| Test | What it proves |
| --- | --- |
| `crash.batch_is_whole`, `crash.spilled_batch_is_whole` | A batch stopped at any write or flush leaves one commit whole |
| `crash.retention_is_whole`, `crash.symbols_are_whole` | So do a truncate, a range delete, a drop and a define |
| `crash.recovery_is_restartable` | Recovery stopped at any write or flush is done again |
| `crash.open_readers_see_through_it` | A reader already open, and its backup, see one commit whole |
| `crash.failed_call_then_crash` | After a failed write or flush the handle holds one commit, and a crash in its next keeps it |
| `spill.crash_safety_torn_meta` | With one meta zeroed the store opens on the other; with both, `DD_MALFORMED` |
| `spill.spill_with_rollback` | A duplicate after spilling is `DD_EXISTS`, and the count is unchanged |
| `spill.spill_aborted_then_reopen` | Pages spilled by a failed write are unreachable after reopening |
| `spill.rollback_preserves_recycled_page` | A recycled page survives a failed write; `cdb_verify` passes |
| `spill.spill_concurrent_reader` | A second handle sees each commit, and no lock stays held |
| `fault.io_write_failure_unwinds` | A failed write is reported, the handle stays usable, the file opens |
| `fault.io_fsync_failure_is_reported` | A failed flush is reported; the file holds the old commit or the new |
| `fault.io_read_failure_is_reported` | A failed read is `DD_IO`, never a wrong answer, and leaks nothing |
| `api.backup_only_publishes_complete_new_files` | A failed backup leaves no copy and no lock; a second is `DD_EXISTS` |
| `integrity.open_preserves_foreign_files` | Text, zeros and damaged files are `DD_MALFORMED` and unchanged |
| `integrity.open_checks_extent_and_retries_format` | A short file is refused; an interrupted format formats again |

`candledb-cache16` and `candledb-cache32` run every suite but `crash`, which sets its own, with a cache of 16 and 32
pages, where a leaked pin fails at once, and `candledb-audit` runs them all over `candledb_audit`.

## Where this lives

- [include/candledb.h](../include/candledb.h): the contracts, constants and flags; `CDB_MAGIC`, `CDB_FORMAT_VERSION`.
- [src/candledb.c](../src/candledb.c): the layouts `meta_page`, `undo_page`, `symdir_slot`, `freelist_header`,
  `root_page` and `leaf_header`; the journal `undo_write`, `undo_find`, `undo_apply` and `io_read`; the cache
  `page_pin`, `cache_evict` and `cache_flush`; the transactions `write_begin`, `write_recover`, `read_begin`,
  `txn_commit`, `txn_discard` and `db_refresh_meta`; opening `db_load`, `db_blank` and `db_format_fresh`; the index
  `symdir_lookup`, `leaf_repack_put` and `leaf_rekey`; scans `iter_start` and `iter_refill`; `backup_pages`,
  `cdb_verify` and `cdb_debug_check`.
- [src/cdb_base.h](../src/cdb_base.h): `CDB_CHECK`, the checksum, the audit hook and the test hooks.
- [src/cdb_os_win.c](../src/cdb_os_win.c) and [src/cdb_os_posix.c](../src/cdb_os_posix.c): the operating system's
  host.
- [CMakeLists.txt](../CMakeLists.txt): the targets, the checksum files, the suites and the checks.
- [tests/cdb_test.h](../tests/cdb_test.h): `cdb_mem_fs`, its faults, and `cdb_fixture`.
