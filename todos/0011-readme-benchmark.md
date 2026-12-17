# README benchmark numbers

Filed: 2026-12-16

Goal: add measured, dated performance numbers to the `README.md` hero.
Deferred at filing: public docs were written 2026-12-16 with a
performance-led hero chosen but "benchmark, but not now", so the README
currently makes no quantitative speed claim.

Where: `README.md` opening. `docs/architecture.md` holds internal arena-density
measurements only (e.g. sqlite3.c source/arena sizes) — not user-facing
timings; do not copy them as benchmarks.

Unknowns: which operation the claim should cover (cold `init`, one-shot
query, or session query), the reference codebase and machine, and the
measurement method. Settle these before measuring; date the numbers in
the README.
