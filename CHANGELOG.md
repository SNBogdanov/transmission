# Changelog

## Unreleased

### Added

- `wanted_size`, `wanted_completed_size`, and `wanted_valid_size` torrent fields
  (`torrent_get`): total size of the wanted files, the total size of those
  wanted files that are downloaded in full, and the valid bytes among the
  wanted files (partial files included). Unlike `size_when_done`, they do not
  count data already downloaded into files that are no longer wanted.
  Camel-case aliases `wantedSize`, `wantedCompletedSize`, and
  `wantedValidSize` are accepted for clients that use the old naming.
- Archive RPC (`torrent_archive`) for saving, restoring, batch restoring,
  moving, exporting, importing, creating, deleting, and listing archives.
- Archive list sorting by name, size, added date, archived date, and folder,
  with ascending/descending order and label filtering.
- `torrent_archive.delete` to remove one archived entry.
- `torrent_archive.view` to return a ZIP bundle with an entry's `.torrent` and
  `.resume` files; `download` is accepted as an alias.
- `queue_move_to_end_enabled` and `queue_move_to_end_minutes`: inactive
  downloads with no valid data are moved to the end of the download queue and
  reported as waiting. Torrents with high bandwidth priority are exempt and keep
  their queue position.
- Per-torrent `incomplete_dir` and the `torrent_set_incomplete_dir` RPC method.
- Read-only `topic_name` and `topic_url` torrent fields sourced from the
  top-level metainfo `topic name` and `topic url` entries.
- `metadata_only` torrent field: a magnet added with this flag stops as soon as
  its metadata is complete instead of downloading the data. The flag is
  accepted by `torrent-add`, can be changed with `torrent-set`, returned by
  `torrent-get`, and is persisted in the resume file while pending.
- `min_free_space` and `min_free_space_resume_margin` session settings.
- `TR_STATUS_SCRIPT_RUNNING` (`status = 9`) while a torrent-done script is
  running and `TR_STATUS_MOVING` (`status = 10`) while completed data is being
  moved. Clients that do not negotiate `status/v2` receive the previous
  `TR_STATUS_DOWNLOAD` value instead.
- Move-completed/partial-file, script-torrent-done-remove, and
  force-finish-partial-files settings.
- Auto-priority per torrent (`auto_priority`) with session defaults
  `auto_priority_enabled`, `auto_priority_max_high`, and `auto_priority_sort`.
  Wanted incomplete files are sorted by id, name, or size and split into
  thirds, with the high-priority group capped by `auto_priority_max_high`;
  a single remaining file stays normal. Unwanted and completed files stay
  normal. Manual file-priority changes disable it until it is re-enabled via
  `torrent-set`. Changing `auto_priority_max_high` or `auto_priority_sort` via
  `session-set` immediately re-applies priorities to torrents that have
  `auto_priority` enabled.

### Fixed

- Completion moves no longer copy unwanted or partial files and no longer
  reserve space for them. A completed torrent moves only its wanted files (a
  wanted file stored as `.part` is renamed and moved); everything else stays in
  the source directory. `move_partial_files_enabled` still applies to location
  changes. This unblocked a completed torrent that waited for space because the
  move counted ~35 GB of unwanted data on top of the ~28 GB of wanted files.
- Upstream hardening picked into the fork: disk reads and writes are rejected
  outside the torrent, out-of-range peer requests/piece data are dropped,
  magnet metadata is capped at 8 MiB, file-priority and wanted-file indices are
  bounds-checked, the JSON parser tolerates empty and duplicate keys, the RPC
  session id is no longer exposed via CORS, `tr_peerMsgs` is kept alive for the
  duration of io callbacks, partially received blocks are capped at 8 per peer,
  `HAVE` messages are ignored until a magnet's metainfo arrives, and webseed
  data past the requested range is ignored.
- Block requests are throttled once half of the per-torrent write queue is
  pending (32 MiB of the 64 MiB cap), and each peer's request window is capped
  by the queue's remaining headroom. Previously the daemon kept requesting
  until the queue was completely full, so on slow storage the extra blocks were
  rejected with `EAGAIN`, downloaded again, and the same data was written over
  and over.
- Piece verification that runs while a script holds the torrent's data lock is
  retried once per second instead of leaving the torrent with a local error such
  as `Couldn't verify piece #494: Device or resource busy (16)`. This used to
  happen whenever a torrent finished while its done script was running.
- Blocks whose asynchronous write finishes after the sending peer has
  disconnected are now credited to the torrent. Previously the completion event
  was dropped with the peer, so the daemon kept re-downloading data that was
  already on disk; a slow write queue could waste most of the incoming traffic
  (one torrent downloaded ~10 GB to keep ~1 GB).
- A completed torrent whose wanted files are no longer in the incomplete or
  download directory is not retried for a completion move on every start. The
  move is skipped with a warning instead of failing with a misleading
  `No such file or directory` error, which happened after a done script moved
  the data elsewhere and the torrent was not removed afterwards.
- Nonstandard top-level torrent metadata (for example hamster.is `cover url`
  and `description` fields) is ignored without warning.
- Archive entries keep the display names stored in their `.resume` files.
- Torrents paused by the minimum-free-space guard keep their run intent across
  daemon restarts.
- Space-paused torrents resume only when free-space headroom returns or their
  files are already fully allocated. A small remaining tail no longer lets an
  unallocated torrent start and consume new space.
- Diagnostic logs for local-data write backpressure, piece verification
  failures, and torrent completeness changes.
- Torrents that hit local write backpressure no longer receive new block
  requests until the write queue drains.
- Torrents selected by a script-runner job report `TR_STATUS_SCRIPT_RUNNING`
  (`status = 9`) for the duration of that job.
- A completed torrent is not partially moved when a wanted file is missing:
  the move now fails before moving/copying anything or removing source
  directories.
- Script-runner, torrent-done, and torrent-done-seeding scripts hold a
  per-torrent data lock while they run: local data descriptors are closed,
  reads, writes, and verification are rejected, and the lock is released when
  the script exits, times out, or is canceled.
- Completed torrents are no longer reported as seeding (status `6`) or
  finished (`isFinished`) until the move to the download directory finishes,
  so download clients do not import files too early. Seeding is paused during
  the move and resumed afterwards.
- Reduced memory pressure by capping pending writes and applying backpressure.
- Completed-torrent moves no longer move `.part` files of unwanted files into
  the download directory; they stay in the incomplete directory to be cleaned
  there.
- Interrupted removals of torrent data no longer leave `<name>__XXXXXX`
  staging directories behind; stale staging directories are cleaned up before
  the next removal.
- Corrupt pieces are no longer re-requested from the peers that contributed to
  them. The exclusion is remembered per peer address and survives reconnects
  from another port. Only a peer that contributes to five distinct bad pieces
  is banned for the torrent. Peer bans are lifted on the next successful
  tracker announce, so a temporarily bad peer gets another chance.
