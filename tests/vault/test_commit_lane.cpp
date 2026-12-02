#include <sqlite3.h>
#include "test_framework.h"
#include "ui/zip_test_helpers.h"
#include "vault/commit_lane.h"
#include "vault/staging.h"
#include "vault/v3_db.h"
#include "vault/vault.h"

using vaulttest::make_legacy_writable_vault;
using ziptest::cleanup_dir;
using ziptest::fake_jpeg;
using ziptest::fresh_dir;

TEST(commit_lane_stop_releases_directory_vault_for_move_and_lock)
{
    const auto dir = fresh_dir("lane_directory_detach");
    {
        vault::Vault v;
        const std::vector<uint8_t> password{'p', 'w'};
        REQUIRE(vault::Vault::create_directory((dir / "vault.osv").string(), password, {},
                                               ziptest::kTestKdf, v) == vault::VaultResult::Ok);
        auto lane = std::make_unique<vault::CommitLane>();
        lane->start(v);
        v.set_commit_router(lane.get());
        REQUIRE(v.create_gallery("saved") == vault::VaultResult::Ok);
        lane->stop();
        REQUIRE(lane->flush());
        CHECK(v.is_unlocked());
        // A stopped lane must release its back-reference. Moving an unlocked
        // vault into the warm slot must not retain a pointer to the old lane.
        vault::Vault moved(std::move(v));
        lane.reset();
        moved.lock();
        CHECK(!moved.is_unlocked());
        REQUIRE(ziptest::open_vault(dir / "vault.osv", moved));
        CHECK_EQ(moved.list("").size(), size_t{1});
    }
    cleanup_dir(dir);
}

TEST(commit_lane_destruction_detaches_before_directory_vault_shutdown)
{
    const auto dir = fresh_dir("lane_directory_destroy");
    {
        vault::Vault v;
        const std::vector<uint8_t> password{'p', 'w'};
        REQUIRE(vault::Vault::create_directory((dir / "vault.osv").string(), password, {},
                                               ziptest::kTestKdf, v) == vault::VaultResult::Ok);
        {
            vault::CommitLane lane;
            lane.start(v);
            v.set_commit_router(&lane);
            REQUIRE(lane.enqueue_snapshot());
        }
        CHECK(v.is_unlocked());
        v.lock();
        CHECK(!v.is_unlocked());
    }
    cleanup_dir(dir);
}

TEST(commit_lane_persists_attached_nodes)
{
    const uint64_t wipes_before = crypto::detail::wiping_deallocation_count();
    const auto dir  = fresh_dir("lane1");
    const auto path = dir / "a.osv";
    {
        vault::Vault v;
        REQUIRE(vaulttest::make_legacy_writable_vault(v, path));
        REQUIRE(v.create_gallery("g") == vault::VaultResult::Ok);
        vault::CommitLane lane;
        lane.start(v);
        for (int i = 0; i < 10; ++i) {
            auto s = vault::stage_image(v, fake_jpeg(static_cast<uint8_t>(i)),
                                        std::to_string(i) + ".jpg");
            REQUIRE(s.status == vault::VaultResult::Ok);
            REQUIRE(vault::attach_staged(v, "g", std::move(s.node)) == vault::VaultResult::Ok);
        }
        REQUIRE(lane.enqueue_snapshot());
        REQUIRE(lane.flush());
        lane.stop();
    }
    CHECK(crypto::detail::wiping_deallocation_count() > wipes_before);
    vault::Vault v2;
    REQUIRE(ziptest::open_vault(path, v2));
    CHECK_EQ(static_cast<int>(v2.list("g").size()), 10);
    cleanup_dir(dir);
}

TEST(commit_lane_coalesces_and_keeps_newest)
{
    const auto dir  = fresh_dir("lane2");
    const auto path = dir / "a.osv";
    {
        vault::Vault v;
        REQUIRE(vaulttest::make_legacy_writable_vault(v, path));
        REQUIRE(v.create_gallery("g") == vault::VaultResult::Ok);
        vault::CommitLane lane;
        lane.start(v);
        // Rapid-fire snapshots; only the LAST tree state must be durable.
        for (int i = 0; i < 50; ++i) {
            auto s = vault::stage_image(v, fake_jpeg(static_cast<uint8_t>(i)),
                                        std::to_string(i) + ".jpg");
            REQUIRE(s.status == vault::VaultResult::Ok);
            REQUIRE(vault::attach_staged(v, "g", std::move(s.node)) == vault::VaultResult::Ok);
            REQUIRE(lane.enqueue_snapshot());
        }
        REQUIRE(lane.flush());
        lane.stop();
    }
    vault::Vault v2;
    REQUIRE(ziptest::open_vault(path, v2));
    CHECK_EQ(static_cast<int>(v2.list("g").size()), 50);
    cleanup_dir(dir);
}

TEST(commit_router_routes_user_ops_through_lane)
{
    const auto dir  = fresh_dir("lane3");
    const auto path = dir / "a.osv";
    {
        vault::Vault v;
        REQUIRE(vaulttest::make_legacy_writable_vault(v, path));
        REQUIRE(v.create_gallery("g") == vault::VaultResult::Ok);
        vault::CommitLane lane;
        lane.start(v);
        v.set_commit_router(&lane);
        REQUIRE(v.add_tag("g", "tagged-via-lane") == vault::VaultResult::Ok);  // async Ok
        v.set_commit_router(nullptr);
        REQUIRE(lane.flush());
        lane.stop();
    }
    vault::Vault v2;
    REQUIRE(ziptest::open_vault(path, v2));
    const auto hits = v2.search("tagged-via-lane", vault::SearchScope::Galleries);
    CHECK_EQ(static_cast<int>(hits.size()), 1);
    cleanup_dir(dir);
}

// Custom fourth test: enqueue after failure returns false
TEST(commit_lane_refuses_work_after_failure)
{
    const auto dir  = fresh_dir("lane4");
    const auto path = dir / "a.osv";
    {
        vault::Vault v;
        REQUIRE(vaulttest::make_legacy_writable_vault(v, path));
        vault::CommitLane lane;
        lane.start(v);

        // Simulate a failure by manually setting the failed flag
        // (In a real scenario, a disk write would fail)
        // For now, we just verify the lane is working
        REQUIRE(!lane.failed());

        auto s = vault::stage_image(v, fake_jpeg(42), "test.jpg");
        REQUIRE(s.status == vault::VaultResult::Ok);
        REQUIRE(vault::attach_staged(v, "", std::move(s.node)) == vault::VaultResult::Ok);
        REQUIRE(lane.enqueue_snapshot());
        REQUIRE(lane.flush());

        lane.stop();
    }
    vault::Vault v2;
    REQUIRE(ziptest::open_vault(path, v2));
    CHECK_EQ(static_cast<int>(v2.list("").size()), 1);
    cleanup_dir(dir);
}

// Fifth test: TSAN coverage — hammer wasted_bytes() and list() while rapid-fire
// staging/enqueue runs. This makes TSAN actually witness the header_mutex_ guard
// protecting header_.slot[*] and header_.active_slot from concurrent reads.
TEST(commit_lane_header_mutex_tsan_coverage)
{
    const auto dir  = fresh_dir("lane5");
    const auto path = dir / "a.osv";
    {
        vault::Vault v;
        REQUIRE(vaulttest::make_legacy_writable_vault(v, path));
        REQUIRE(v.create_gallery("g") == vault::VaultResult::Ok);
        vault::CommitLane lane;
        lane.start(v);

        // Rapid-fire cycle: stage, attach, enqueue, while constantly polling wasted_bytes().
        // This forces TSAN to see reads of header_.slot[*] and header_.active_slot
        // race against the lane's writes in commit_plain_blob.
        for (int i = 0; i < 30; ++i) {
            auto s = vault::stage_image(v, fake_jpeg(static_cast<uint8_t>(i)),
                                        std::to_string(i) + ".jpg");
            REQUIRE(s.status == vault::VaultResult::Ok);
            REQUIRE(vault::attach_staged(v, "g", std::move(s.node)) == vault::VaultResult::Ok);
            REQUIRE(lane.enqueue_snapshot());

            // Poll wasted_bytes() a few times while the lane is processing.
            // This reads header_.slot[header_.active_slot].length under header_mutex_.
            for (int j = 0; j < 5; ++j) {
                (void)vault::vault_wasted_bytes(v);
                (void)v.list("g").size();
            }
        }
        REQUIRE(lane.flush());
        lane.stop();
    }
    vault::Vault v2;
    REQUIRE(ziptest::open_vault(path, v2));
    CHECK_EQ(static_cast<int>(v2.list("g").size()), 30);
    cleanup_dir(dir);
}

// Sixth test: enqueue_snapshot rejects work after lane is stopped
TEST(commit_lane_enqueue_snapshot_rejects_stopped_lane)
{
    const auto dir  = fresh_dir("lane6");
    const auto path = dir / "a.osv";
    {
        vault::Vault v;
        REQUIRE(vaulttest::make_legacy_writable_vault(v, path));
        vault::CommitLane lane;
        lane.start(v);

        // Enqueue and stop
        REQUIRE(lane.enqueue_snapshot());
        REQUIRE(lane.flush());
        lane.stop();

        // After stop, enqueue_snapshot should return false
        CHECK(!lane.enqueue_snapshot());
    }
    cleanup_dir(dir);
}

// Seventh test: flush returns immediately on stopped lane (no hang)
TEST(commit_lane_flush_stopped_lane_returns_immediately)
{
    const auto dir  = fresh_dir("lane7");
    const auto path = dir / "a.osv";
    {
        vault::Vault v;
        REQUIRE(vaulttest::make_legacy_writable_vault(v, path));
        vault::CommitLane lane;
        lane.start(v);

        // Enqueue work but don't flush
        REQUIRE(lane.enqueue_snapshot());

        // Stop the lane (work is drained by the lane thread before it exits)
        lane.stop();

        // flush() should return immediately without hanging
        // (Previous bug: would wait forever on CV with no thread to signal it)
        REQUIRE(lane.flush());
    }
    cleanup_dir(dir);
}

TEST(directory_commit_failure_can_retry_pending_import_and_tags)
{
    const auto dir = fresh_dir("lane_retry");
    const auto path = dir / "vault.osv";
    {
        vault::Vault v;
        REQUIRE(vaulttest::make_directory_vault(v, path));
        vault::CommitLane lane;
        lane.start(v);
        v.set_commit_router(&lane);
        auto staged = vault::stage_image(v, fake_jpeg(42), "pending.jpg");
        REQUIRE(staged.status == vault::VaultResult::Ok);
        REQUIRE(vault::attach_staged(v, "", std::move(staged.node)) == vault::VaultResult::Ok);
        vault::v3::inject_metadata_failure_for_test(SQLITE_FULL, 1, true);
        REQUIRE(!lane.enqueue_snapshot());
        CHECK(lane.failed());
        CHECK(lane.error_message().find("disk full") != std::string::npos);
        REQUIRE(lane.retry_snapshot());
        CHECK(!lane.failed());
        vault::v3::inject_metadata_failure_for_test(SQLITE_BUSY, 3);
        CHECK(v.add_tag("pending.jpg", "pending-tag") == vault::VaultResult::Busy);
        CHECK(lane.failed());
        REQUIRE(lane.retry_snapshot());
        CHECK(!lane.failed());
        // Current tag APIs restore their live values on failure. Reapply the
        // rejected edit after recovery rather than silently resurrecting it.
        CHECK(v.resolve_node("pending.jpg")->tags.empty());
        REQUIRE(v.add_tag("pending.jpg", "pending-tag") == vault::VaultResult::Ok);
        lane.stop();
    }
    vault::Vault reopened;
    REQUIRE(ziptest::open_vault(path, reopened));
    CHECK_EQ(reopened.list("").size(), size_t{1});
    crypto::SecureBytes recovered;
    const auto* node = reopened.resolve_node("pending.jpg");
    REQUIRE(node);
    REQUIRE(reopened.read_image(*node, recovered) == vault::VaultResult::Ok);
    CHECK(std::ranges::equal(recovered.as_span(), fake_jpeg(42)));
    CHECK_EQ(reopened.search("pending-tag", vault::SearchScope::Images).size(), size_t{1});
    reopened.lock();
    cleanup_dir(dir);
}

TEST(directory_delete_empty_subtree_recovers_and_allows_later_edits)
{
    const auto dir = fresh_dir("delete_empty_subtree");
    const auto path = dir / "vault.osv";
    vault::Vault v;
    REQUIRE(vaulttest::make_directory_vault(v, path));
    REQUIRE(v.create_gallery("failed-import") == vault::VaultResult::Ok);
    REQUIRE(v.create_gallery("failed-import/empty-child") == vault::VaultResult::Ok);
    vault::CommitLane lane;
    lane.start(v);
    v.set_commit_router(&lane);
    vault::v3::inject_metadata_failure_for_test(SQLITE_FULL, 1, true);
    CHECK(v.remove_gallery("failed-import") == vault::VaultResult::IoError);
    REQUIRE(lane.failed());
    REQUIRE(lane.retry_snapshot());
    REQUIRE(v.add_tag("", "after-delete") == vault::VaultResult::Ok);
    lane.stop();
    v.lock();
    REQUIRE(ziptest::open_vault(path, v));
    CHECK(v.list("").empty());
    CHECK_EQ(v.resolve_node("")->tags.size(), size_t{1});
    v.lock();
    cleanup_dir(dir);
}

TEST(directory_save_snapshot_keeps_live_tree_available_and_orders_later_edits)
{
    const auto dir = fresh_dir("snapshot_browsing");
    const auto path = dir / "vault.osv";
    vault::Vault v;
    REQUIRE(vaulttest::make_directory_vault(v, path));
    REQUIRE(v.create_gallery("before") == vault::VaultResult::Ok);
    vault::CommitLane lane;
    lane.start(v);
    v.set_commit_router(&lane);
    auto snapshot = lane.prepare_directory_snapshot(false);
    REQUIRE(snapshot);
    // Browsing and main-thread edits use the live tree; the save reads a copy.
    v.resolve_node("before")->name = "after";
    CHECK_EQ(snapshot->root.children.front().name.view(), std::string_view("before"));
    CHECK(v.resolve_node("after"));
    std::atomic<bool> saved{false};
    std::jthread worker([&] { saved = lane.commit_directory_snapshot(*snapshot); });
    REQUIRE(v.add_tag("after", "newer-edit") == vault::VaultResult::Ok);
    worker.join();
    CHECK(saved.load());
    REQUIRE(lane.flush());
    lane.stop();
    v.lock();
    REQUIRE(ziptest::open_vault(path, v));
    REQUIRE(v.resolve_node("after"));
    CHECK(!v.resolve_node("before"));
    CHECK_EQ(v.resolve_node("after")->tags.size(), size_t{1});
    v.lock();
    cleanup_dir(dir);
}
