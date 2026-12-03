# Vault save diagnostics and recovery

Directory metadata save failures now retain the failing operation, classified reason,
SQLite extended result code, OS error code, and number of attempts. Logs contain only
static labels and numeric codes, never database error text, SQL values, tags, or names.
The Imports banner and gallery import footer display the same diagnostic, including
failures from synchronous tag/settings edits outside the commit lane.

Busy/locked failures receive at most three transaction attempts, with a 100 ms SQLite
busy timeout per attempt and 25/50 ms delays between attempts. Every retry requires
successful rollback and restored autocommit. The connection's normal 5 s timeout is
restored afterwards. Disk-full, I/O, constraint, validation, corruption, and version
errors are not automatically retried. Corruption/version errors and failed rollback
prevent further attempts on that database session.

For a recoverable failure, keep the vault open, address the reported cause, then open
Imports (Shift+I) and press R to retry saving the live snapshot. This saves pending live metadata. Tag APIs that roll back a failed edit require
reapplying that edit after recovery. Successfully saved changes clear the error and resume pending import work.
The queue pauses attachment and the start of further tasks after observing a failure;
an already-running worker may finish staging its task. Pending objects and records
remain in memory/session storage for recovery. No plaintext recovery file is created.
Legacy single-file writers retain their existing hard-stop behavior.

A failed save is not durable. Failed saves count as busy, suppressing idle auto-lock
and using the existing explicit-lock confirmation. Confirming lock or exiting still destroys unsaved
in-memory metadata; the banner advises keeping the vault open and original inputs.
This change does not recover metadata already lost by closing a previous session.

Regression coverage exercises exhausted/recovered busy retries, full-disk failure
before COMMIT with rollback, constraint diagnostics, fatal corruption, pending image
and tag persistence after manual retry, and paused import queue recovery followed by
cold reopen. Debug, Release, ASAN and no-AV checks plus PR CI are delivery gates.

## Empty subtree deletion failure (SQLite 1811)

Deleting a gallery containing an empty subgallery could fail with
SQLITE_CONSTRAINT_TRIGGER (1811), because nodes.parent_id uses ON DELETE RESTRICT.
The unordered bulk DELETE could visit the parent before its obsolete child; marking
that foreign key deferred does not defer RESTRICT. Subsequent metadata saves retried
the same live deletion and failed again. Delete obsolete leaf nodes in batches inside
the existing transaction, retaining all foreign-key checks. If no progress is possible
and obsolete nodes remain, roll back rather than silently retaining stale metadata.
Tests reproduce the parent/empty-child failure, verify cold-reopen persistence of
subsequent edits, and cover a failed COMMIT followed by explicit retry.

The recovery action uses an asynchronous save worker. Diagnostic
reads use a separate short-lived mutex so they never wait for database I/O. Failed
save-worker launches can also be retried after resource pressure clears.

CI follow-up: pin the git-clang-format wrapper to the formatter major as well.
The runner default wrapper started passing --list-ignored to clang-format-18, which
rejects that flag and failed the lint job before examining code.

## Browsing during import saves

The import save worker receives a private secure metadata snapshot instead of borrowing
the live gallery tree. The recurring full-screen saving popup and input/update/navigation
blocks are removed; save progress stays in the import footer. Browsing and media reads
continue while SQL metadata is committed. A later synchronous edit waits for the older
snapshot before committing, preventing a stale save from overwriting newer edits.
Lock/exit still joins the worker. Snapshot launch failures release their commit reservation.

Immutable object lookup has a separate mutex from database writes. Replacement lookup
maps are built off-lock and swapped briefly, so image/video reads do not wait on metadata
fsync or a slow staging writer. Focused tests cover snapshot isolation, commit ordering,
launch-failure cleanup, footer status, and a media read while a writer is deliberately
held pending.

## SonarCloud follow-up

Extract the background snapshot owner into `ImportSaveJob`, leaving scheduling and
retry policy in `ImportQueue`. The job joins before releasing its secure snapshot;
completion still accounts for newer synchronous commits. Conversion publication and
session teardown use a single scoped lock for their state/object mutex pair.
Encapsulate per-thread database fault injection and simplify diagnostic/conditional
expressions without changing retry limits or the displayed recovery choices.
