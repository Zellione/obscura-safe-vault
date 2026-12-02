#include "commit_lane.h"

#include <cassert>

#include "index_io.h"
#include "platform/error_log.h"
#include "v3_read_session.h"
#include "vault.h"

namespace vault {

CommitLane::~CommitLane()
{
    stop();
}

void CommitLane::start(Vault& v)
{
    assert(!running() && "CommitLane already running");
    v_ = &v;
    thread_ = std::jthread(&CommitLane::worker_loop, this);
}

bool CommitLane::enqueue_snapshot()
{
    if (!v_) return false;
    if (!running()) return false;  // Lane thread is not running; reject work
    if (failed()) return false;

    // Directory metadata already has a transactional durability interface. Keep
    // this on the tree-owning caller thread; the legacy worker only understands
    // single-file index blobs and must never touch a directory session.
    if (v_->v3_) {
        if (stopping_.load()) return false;
        if (v_->commit_index() != VaultResult::Ok) {
            failed_.store(true);
            platform::log_error("Vault", "commit lane: " + error_message());
            return false;
        }
        failed_.store(false);
        return true;
    }

    // Serialize the index tree (main-thread-only, no lock needed for tree).
    // This happens OUTSIDE mu_ since the tree is not protected by header_mutex_.
    IndexIoContext ctx{
        .fp_           = v_->fp_,
        .header_       = v_->header_,
        .master_key_   = v_->master_key_,
        .root_         = v_->root_,
        .saved_searches_ = v_->saved_searches_,
        .settings_     = v_->settings_,
        .header_mutex_ = v_->header_mutex_.get(),
    };

    crypto::WipingBytes blob;
    if (!index_io::serialize_plain_index(ctx, blob)) {
        return false;
    }

    // Take the lock and enqueue the blob, replacing any not-yet-written pending blob.
    // Re-check failed() and running() under mu_ — the worker may have failed during a previous
    // commit, the lane may have stopped, and we must not queue new work after a hard failure (data-loss race).
    {
        std::lock_guard lk(mu_);
        if (failed()) return false;
        if (stopping_.load()) return false;  // Stopped, no new work
        pending_ = Pending{.plain = std::move(blob), .generation = next_gen_++};
        cv_.notify_all();
    }

    return true;
}

std::unique_ptr<DirectorySnapshot> CommitLane::prepare_directory_snapshot(bool retry)
{
    if (!v_ || !v_->v3_ || !running() || stopping_.load() || (failed() && (!retry || !can_retry())))
        return {};
    auto snapshot = std::make_unique<DirectorySnapshot>(
        DirectorySnapshot{v_->root_, v_->settings_, v_->saved_searches_});
    std::lock_guard lock(mu_);
    if (in_flight_ || pending_) return {};
    in_flight_ = true;
    return snapshot;
}

bool CommitLane::commit_directory_snapshot(const DirectorySnapshot& snapshot)
{
    const bool saved = v_->v3_->commit_metadata(snapshot.root, snapshot.settings,
                                                snapshot.searches) == v3::ReadStatus::Ok;
    failed_.store(!saved);
    cancel_directory_snapshot();
    return saved;
}

void CommitLane::cancel_directory_snapshot() noexcept
{
    std::lock_guard lock(mu_);
    in_flight_ = false;
    cv_.notify_all();
}

bool CommitLane::flush()
{
    std::unique_lock lk(mu_);

    // If the lane is not running, return immediately
    if (stopping_.load()) {
        // Lane is stopped. Check if there's stranded work (should never happen in normal flow)
        if (pending_ || in_flight_) {
            platform::log_error("Vault", "commit lane: stranded work when flushing stopped lane");
            return false;
        }
        return !failed();  // Return success if no pending work and not failed
    }

    // Lane is running: wait for pending work to complete
    cv_.wait(lk, [this] { return !pending_ && !in_flight_; });
    return !failed();
}

bool CommitLane::failed() const noexcept
{
    if (v_ && v_->v3_) return v_->v3_->commit_diagnostic().status != v3::DbStatus::Ok;
    return failed_.load();
}

bool CommitLane::can_retry() const noexcept
{
    return v_ && v_->v3_ && running() && !stopping_.load() &&
           v_->v3_->commit_diagnostic().retry_safe;
}

bool CommitLane::retry_snapshot()
{
    if (!can_retry()) return false;
    const bool saved = v_->commit_index() == VaultResult::Ok;
    failed_.store(!saved);
    return saved;
}

std::string CommitLane::error_message() const
{
    if (v_ && v_->v3_) return v3::commit_error_message(v_->v3_->commit_diagnostic());
    return failed() ? "legacy index write failed; reopen required" : "";
}

void CommitLane::stop() noexcept
{
    if (!running()) return;

    (void)flush();  // External directory snapshot workers must finish before detachment.

    // Signal the worker to stop.
    {
        std::lock_guard lk(mu_);
        stopping_.store(true);
        cv_.notify_all();
    }

    // Wait for the thread to finish (jthread joins automatically on destruction,
    // but we explicitly call it here for clarity).
    if (thread_.joinable()) {
        thread_.join();
    }

    // App can destroy the lane while keeping the vault open (for example while
    // choosing another vault). Never leave its router pointing at freed storage.
    // Clear only our binding: a replacement lane may already own the router.
    failed_.store(failed());
    if (v_ && v_->commit_router_ == this) v_->commit_router_ = nullptr;
    v_ = nullptr;
}

bool CommitLane::running() const noexcept
{
    return thread_.joinable();
}

bool CommitLane::idle() const
{
    std::lock_guard lk(mu_);
    return !pending_ && !in_flight_;
}

void CommitLane::worker_loop()
{
    while (true) {
        std::optional<Pending> work;

        // Wait for work or shutdown signal.
        {
            std::unique_lock lk(mu_);
            cv_.wait(lk, [this] { return pending_ || stopping_.load(); });

            // Check if we should exit: stopping && no pending work.
            if (stopping_.load() && !pending_) {
                break;
            }

            // Take the pending work if it exists.
            if (pending_) {
                work = std::move(*pending_);
                pending_.reset();
                in_flight_ = true;
            }
        }

        // Process the work outside the lock.
        if (work) {
            // Build IndexIoContext for the commit operation.
            IndexIoContext ctx{
                .fp_           = v_->fp_,
                .header_       = v_->header_,
                .master_key_   = v_->master_key_,
                .root_         = v_->root_,
                .saved_searches_ = v_->saved_searches_,
                .settings_     = v_->settings_,
                .header_mutex_ = v_->header_mutex_.get(),
            };

            // Acquire the vault write mutex and commit the blob.
            {
                std::lock_guard wl(*v_->write_mutex_);
                if (index_io::commit_plain_blob(ctx, work->plain) != VaultResult::Ok) {
                    failed_.store(true);
                    platform::log_error("Vault", "commit lane: index write failed");
                }
            }

            // Mark the work as done and notify waiters.
            {
                std::lock_guard lk(mu_);
                in_flight_ = false;
                last_written_gen_ = work->generation;
                cv_.notify_all();
            }
        }
    }
}

}  // namespace vault
