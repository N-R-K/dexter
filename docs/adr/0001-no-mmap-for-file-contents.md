# 1. No mmap for file contents

- Status: Accepted
- Date: 2026-12-12

## Context

Sources and segments are read whole into the arena (`os_read_file`).
Mapping files instead was considered so a source need not be copied
into the arena (see [parse-memory-footprint-reduction.md](../parse-memory-footprint-reduction.md)).

## Decision

File contents — source files and segment files — are never `mmap`'d.
The rejection is permanent: there is no revisit trigger. The anonymous
mapping backing the startup arena reservation is unaffected; it maps
no file. This decides nothing about malloc-backed buffers.

Two reasons, either sufficient:

1. **A second lifetime discipline.** Every mapping needs its own
   managed lifetime (`munmap` at exactly the right point, on every
   path). dexter's storage discipline is one arena snapshot per pass,
   rewound wholesale; a mapped file cannot join it, so two lifetime
   schemes would coexist and every consumer would have to know which
   buffers outlive an arena rewind and which do not.
2. **Mapping files is finicky and unreliable in practice.**
   Reading a mapped page can fail at any access — the file truncated,
   disconnected from a network drive, or replaced under the mapping
   raises `SIGBUS` at an arbitrary read, not a catchable error return.
   Handling it needs global signal handlers with `siglongjmp` out of
   the handler, which fights dexter's multithreaded workers and any
   third-party handler; on Windows a mapping locks the file against
   the delete/rename our temp-file segment writes rely on; and on
   32-bit builds a large mapping exhausts virtual address space
   outright. See <https://www.sublimetext.com/blog/articles/use-mmap-with-care>.

## Consequences

- Reads stay whole-file through `os_read_file`/`os_pread`; no `os_*`
  mmap primitive, no signal-handler machinery, no safe-mmap wrappers.
- The arena keeps holding source copies; that cost is accepted (see
  the parse-memory doc for its size on the largest known file).
