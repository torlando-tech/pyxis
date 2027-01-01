#include "ChatWindow.h"

#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <set>
#include <string>
#include <vector>

namespace {

using Pyxis::Chat::ChatWindow;
using Pyxis::Chat::makeChatScrollDecision;

struct Item {
    std::size_t message_hash;
    std::size_t history_index;
    bool delivered;
};

using Window = ChatWindow<Item, int>;

std::size_t tests_run = 0;

void fail(const char* expression, int line) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    std::exit(1);
}

#define CHECK(expression) do { if (!(expression)) { fail(#expression, __LINE__); } } while (false)

void beginTest() {
    ++tests_run;
}

struct Harness {
    std::vector<Item> stored;
    std::vector<Item> retained;
    Window window{50};
    std::set<int> live_rows;
    std::set<std::size_t> skipped;
    std::set<std::size_t> evicted_hashes;
    std::size_t next_hash = 100;

    // ChatScreen fill state mirrored by the behavioral scenarios below.
    bool fill_active = false;
    bool fill_reverse = false;
    bool keep_bottom = false;
    bool resume_newest_forward_fill = false;
    bool loading_more = false;
    std::size_t fill_target = 0;
    std::size_t generation = 0;
    std::size_t pending_generation = 0;
    std::size_t pending_new_start = 0;
    bool pending_reverse = false;
    std::vector<std::size_t> pending_hashes;
    std::vector<std::size_t> pending_indices;
    std::size_t bottom_scrolls = 0;
    bool last_read = false;
    bool deferred_newest_read = false;
    bool viewport_at_bottom = false;
    bool route_visible = true;
    std::size_t deferred_read_callbacks = 0;

    void pushBack(const Item& item) {
        if (skipped.count(item.history_index)) {
            return;
        }
        const int row = static_cast<int>(item.message_hash + 1);
        int evicted = -1;
        window.push_back(item, row, &evicted);
        if (evicted >= 0) {
            live_rows.erase(evicted);
        }
        live_rows.insert(row);
    }

    void pushFront(const Item& item) {
        if (skipped.count(item.history_index)) {
            return;
        }
        const int row = static_cast<int>(item.message_hash + 1);
        int evicted = -1;
        window.push_front(item, row, &evicted);
        if (evicted >= 0) {
            live_rows.erase(evicted);
        }
        live_rows.insert(row);
    }

    explicit Harness(std::size_t count = 100) {
        stored.reserve(count + 10);
        for (std::size_t i = 0; i < count; ++i) {
            stored.push_back(Item{i, i, false});
        }
        next_hash = count;
        retained = stored;
        resetNewest();
    }

    void resetNewest() {
        const std::size_t initial = stored.size() < 3 ? stored.size() : 3;
        window.reset(stored.size(), initial);
        for (std::size_t i = window.start(); i < window.end(); ++i) {
            pushBack(stored[i]);
        }
    }

    bool olderPage(std::size_t batch = 10) {
        const std::size_t old_start = window.start();
        if (old_start == 0) {
            return false;
        }
        const std::size_t new_start = old_start > batch ? old_start - batch : 0;
        for (std::size_t i = old_start; i > new_start;) {
            --i;
            pushFront(stored[i]);
        }
        window.set_range(new_start, window.end(), window.all_count());
        return true;
    }

    bool newerPage(std::size_t batch = 10) {
        const std::size_t old_end = window.end();
        if (old_end == window.all_count()) {
            return false;
        }
        const std::size_t new_end = old_end + batch < window.all_count()
                                        ? old_end + batch
                                        : window.all_count();
        for (std::size_t i = old_end; i < new_end; ++i) {
            pushBack(stored[i]);
        }
        window.set_range(window.start(), new_end, window.all_count());
        return true;
    }

    void commitReverseBatch(std::size_t start, std::size_t end) {
        std::vector<std::size_t> hashes;
        std::vector<std::size_t> indices;
        std::vector<Item> rendered;
        for (std::size_t i = start; i < end; ++i) {
            hashes.push_back(stored[i].message_hash);
            indices.push_back(i);
            if (skipped.count(i)) {
                continue;
            }
            pushBack(stored[i]);
            rendered.push_back(stored[i]);
        }
        window.beginNewestPage(window.end(), end);
        window.recordRenderedBatch(hashes, indices, rendered);
        window.set_range(window.start(), end, window.all_count());
    }

    bool liveArrival() {
        const std::size_t index = next_hash++;
        Item item{index, index, false};
        stored.push_back(item);
        std::size_t evicted = 0;
        const bool was_newest = window.history_appended(stored.size(), &evicted);
        CHECK(evicted == 0);
        if (was_newest) {
            pushBack(item);
        }
        return was_newest;
    }

    bool liveArrivalBounded(std::size_t retention) {
        Item item{next_hash, next_hash, false};
        ++next_hash;
        stored.push_back(item);
        retained.push_back(item);

        std::vector<int> evicted_rows;
        std::size_t evicted_count = 0;
        const bool was_newest = window.history_appended(
            retention, &evicted_count, &evicted_rows);
        if (evicted_count > 0) {
            for (std::size_t i = 0; i < evicted_count; ++i) {
                evicted_hashes.insert(retained[i].message_hash);
            }
            stored.erase(stored.begin(), stored.begin() + evicted_count);
            retained.erase(retained.begin(), retained.begin() + evicted_count);
            for (auto& old : stored) {
                old.history_index -= evicted_count;
            }
            for (auto& old : retained) {
                old.history_index -= evicted_count;
            }
        }
        for (int row : evicted_rows) {
            live_rows.erase(row);
        }
        item.history_index = stored.size() - 1;
        stored.back().history_index = item.history_index;
        if (was_newest) {
            pushBack(item);
        }
        return was_newest;
    }

    void clearPending() {
        loading_more = false;
        pending_hashes.clear();
        pending_indices.clear();
    }

    void beginColdOpenFill() {
        live_rows.clear();
        skipped.clear();
        evicted_hashes.clear();
        const std::size_t initial = stored.size() < 3 ? stored.size() : 3;
        window.reset(stored.size(), initial);
        for (std::size_t i = window.start(); i < window.end(); ++i) {
            pushBack(stored[i]);
        }
        fill_target = stored.size() > 10 ? stored.size() - 10 : 0;
        window.beginNewestPage(fill_target, window.all_count());
        std::vector<std::size_t> hashes;
        std::vector<std::size_t> indices;
        std::vector<Item> rendered;
        for (std::size_t i = window.start(); i < window.end(); ++i) {
            hashes.push_back(stored[i].message_hash);
            indices.push_back(i);
            rendered.push_back(stored[i]);
        }
        window.recordRenderedBatch(hashes, indices, rendered);
        fill_reverse = false;
        fill_active = window.start() > fill_target;
        keep_bottom = fill_active;
        resume_newest_forward_fill = fill_active;
        clearPending();
        generation = 0;
        bottom_scrolls = 0;
        last_read = false;
        deferred_newest_read = false;
        viewport_at_bottom = false;
        route_visible = true;
        deferred_read_callbacks = 0;
    }

    void captureForwardBatch(std::size_t batch) {
        if (loading_more || window.start() == 0) {
            return;
        }
        const std::size_t old_start = window.start();
        const std::size_t count = batch < old_start ? batch : old_start;
        pending_new_start = old_start - count;
        pending_generation = generation;
        pending_reverse = fill_reverse;
        pending_hashes.clear();
        pending_indices.clear();
        for (std::size_t n = 0; n < count; ++n) {
            const std::size_t index = old_start - 1 - n;
            pending_hashes.push_back(stored[index].message_hash);
            pending_indices.push_back(index);
        }
        loading_more = true;
    }

    bool commitPendingForwardBatch() {
        if (!loading_more) {
            return false;
        }
        if (pending_generation != generation || pending_reverse != fill_reverse) {
            clearPending();
            return false;
        }
        std::vector<Item> rendered;
        for (std::size_t n = 0; n < pending_indices.size(); ++n) {
            const std::size_t index = pending_indices[n];
            if (skipped.count(index)) {
                continue;
            }
            rendered.push_back(stored[index]);
        }
        if (resume_newest_forward_fill && !rendered.empty() &&
            rendered.size() > window.capacity() - window.size()) {
            clearPending();
            if (window.at_newest() &&
                window.size() == window.end() - window.start()) {
                window.rebaseNewestPage(window.start(), window.end());
            }
            stopForwardFill();
            return true;
        }
        for (const Item& item : rendered) {
            pushFront(item);
        }
        window.recordRenderedBatch(pending_hashes, pending_indices, rendered);
        window.set_range(pending_new_start, window.end(), window.all_count());
        clearPending();
        return true;
    }

    void stopForwardFill() {
        const bool deferred = deferred_newest_read;
        deferred_newest_read = false;
        fill_active = false;
        keep_bottom = false;
        resume_newest_forward_fill = false;
        if (deferred && route_visible && viewport_at_bottom &&
            window.isNewestPageRendered()) {
            ++deferred_read_callbacks;
        }
    }

    void finishForwardTick(std::size_t tick_generation, bool tick_reverse) {
        if (generation != tick_generation || tick_reverse != fill_reverse ||
            !fill_active) {
            return;
        }
        if (keep_bottom) {
            ++bottom_scrolls;
        }
        if (window.start() <= fill_target) {
            stopForwardFill();
        }
    }

    void tickForwardFill() {
        if (!fill_active || fill_reverse) {
            return;
        }
        const std::size_t tick_generation = generation;
        const bool tick_reverse = fill_reverse;
        if (window.start() <= fill_target) {
            stopForwardFill();
            return;
        }
        if (!loading_more) {
            const std::size_t remaining = window.start() - fill_target;
            captureForwardBatch(remaining < 2 ? remaining : 2);
            commitPendingForwardBatch();
        }
        finishForwardTick(tick_generation, tick_reverse);
    }

    void drainForwardFill() {
        for (std::size_t guard = 0; fill_active && guard < 100; ++guard) {
            tickForwardFill();
        }
        CHECK(!fill_active);
    }

    bool liveArrivalWithFill(std::size_t retention, bool was_at_bottom = false) {
        last_read = false;
        deferred_newest_read = false;
        viewport_at_bottom = was_at_bottom;
        Item item{next_hash, next_hash, false};
        ++next_hash;
        stored.push_back(item);
        retained.push_back(item);

        bool keep_empty_recovery = false;
        bool resume_forward_fill = false;
        if (fill_active || loading_more) {
            keep_empty_recovery =
                window.messages().empty() && fill_active && fill_reverse &&
                !window.at_newest();
            resume_forward_fill =
                resume_newest_forward_fill && !fill_reverse &&
                window.newestPageTracking() && window.at_newest();
            ++generation;
            if (!keep_empty_recovery && !resume_forward_fill) {
                fill_active = false;
            }
            if (!resume_forward_fill) {
                resume_newest_forward_fill = false;
            }
            keep_bottom = false;
        }

        std::vector<int> evicted_rows;
        std::size_t evicted_count = 0;
        const bool was_newest = window.history_appended(
            retention == 0 ? std::numeric_limits<std::size_t>::max() : retention,
            &evicted_count, &evicted_rows);
        if (evicted_count > 0) {
            for (std::size_t i = 0; i < evicted_count; ++i) {
                evicted_hashes.insert(retained[i].message_hash);
            }
            stored.erase(stored.begin(), stored.begin() + evicted_count);
            retained.erase(retained.begin(), retained.begin() + evicted_count);
            for (auto& old : stored) {
                old.history_index -= evicted_count;
            }
            for (auto& old : retained) {
                old.history_index -= evicted_count;
            }
            std::set<std::size_t> shifted;
            for (const std::size_t index : skipped) {
                if (index >= evicted_count) {
                    shifted.insert(index - evicted_count);
                }
            }
            skipped.swap(shifted);
        }
        for (int row : evicted_rows) {
            live_rows.erase(row);
        }
        item.history_index = stored.size() - 1;
        stored.back().history_index = item.history_index;
        retained.back().history_index = item.history_index;

        if (resume_forward_fill && evicted_count > 0 &&
            window.newestPageTracking()) {
            fill_target = evicted_count < fill_target
                              ? fill_target - evicted_count
                              : 0;
        }
        if (was_newest) {
            const std::size_t page_start =
                stored.size() > 10 ? stored.size() - 10 : 0;
            if (resume_forward_fill && !window.newestPageTracking()) {
                fill_target = page_start;
            }
            window.beginNewestPage(page_start, window.all_count());
            if (resume_forward_fill) {
                fill_active = window.start() > fill_target;
                if (!fill_active) {
                    resume_newest_forward_fill = false;
                }
            }
        }

        std::size_t recovery_end = 0;
        if (!was_newest && (evicted_count > 0 || keep_empty_recovery) &&
            window.replacement_page(10, &recovery_end)) {
            keep_bottom = false;
            resume_newest_forward_fill = false;
            fill_reverse = true;
            fill_target = recovery_end;
            window.beginNewestPage(window.end(), recovery_end);
            fill_active = true;
        }
        if (!was_newest && evicted_count == 0) {
            return false;
        }

        const bool visible_newest = was_newest && was_at_bottom;
        if (was_newest) {
            pushBack(item);
        }
        const bool cold_open_retry =
            fill_active && !fill_reverse && resume_newest_forward_fill;
        deferred_newest_read =
            visible_newest && !window.isNewestPageRendered() && cold_open_retry;
        last_read = visible_newest && window.isNewestPageRendered();
        return last_read;
    }

    void userReversePage() {
        CHECK(window.end() < window.all_count());
        resume_newest_forward_fill = false;
        deferred_newest_read = false;
        keep_bottom = false;
        fill_reverse = true;
        const std::size_t page_start = window.end();
        const std::size_t remaining = window.all_count() - page_start;
        fill_target = remaining > 10 ? page_start + 10 : window.all_count();
        window.beginNewestPage(page_start, fill_target);
        fill_active = true;
    }

    void checkCounts() const {
        CHECK(window.size() <= window.capacity());
        CHECK(window.size() == window.row_count());
        CHECK(window.rows().size() == window.row_count());
        CHECK(live_rows.size() == window.size());
        CHECK(window.rows().size() == live_rows.size());
        CHECK(window.start() <= window.end());
        CHECK(window.end() <= window.all_count());
        for (const auto& entry : window.rows()) {
            bool found = false;
            for (const auto& item : window.messages()) {
                if (item.message_hash == entry.first) {
                    found = true;
                    break;
                }
            }
            CHECK(found);
        }
    }
};

void repeatedOlderPagesAndReturnToNewest() {
    beginTest();
    Harness harness;
    for (int page = 0; page < 10; ++page) {
        CHECK(harness.olderPage());
        harness.checkCounts();
        CHECK(harness.stored.size() == 100);
        CHECK(harness.window.all_count() == 100);
    }
    CHECK(harness.window.start() == 0);
    CHECK(harness.window.end() == 50);
    CHECK(harness.window.size() == 50);
    CHECK(harness.window.messages().front().message_hash == 0);
    CHECK(harness.window.messages().back().message_hash == 49);

    for (int page = 0; page < 5; ++page) {
        CHECK(harness.newerPage());
        harness.checkCounts();
        CHECK(harness.stored.size() == 100);
    }
    CHECK(harness.window.start() == 50);
    CHECK(harness.window.end() == 100);
    CHECK(harness.window.messages().back().message_hash == 99);
    CHECK(harness.window.at_newest());
}

void liveArrivalDuringPagingStaysBounded() {
    beginTest();
    Harness harness;
    for (int page = 0; page < 5; ++page) {
        CHECK(harness.olderPage());
    }
    CHECK(harness.window.size() == 50);
    CHECK(!harness.window.at_newest());

    // Assemble an older page but do not commit it yet. A live arrival during
    // metadata I/O invalidates that generation in ChatScreen; dropping this
    // pending batch models the stale-commit path without touching stored data.
    std::vector<Item> pending;
    for (std::size_t i = harness.window.start(); i > harness.window.start() - 10; --i) {
        pending.push_back(harness.stored[i - 1]);
    }
    CHECK(pending.size() == 10);
    CHECK(!harness.liveArrival());
    harness.checkCounts();
    CHECK(harness.stored.size() == 101);
    CHECK(harness.window.all_count() == 101);
    CHECK(harness.window.size() == 50);

    // Retry the older page after invalidation, then page newer until the live
    // message is reachable. Every intermediate window remains bounded.
    CHECK(harness.olderPage());
    harness.checkCounts();
    while (!harness.window.at_newest()) {
        CHECK(harness.newerPage());
        harness.checkCounts();
    }
    CHECK(harness.window.size() == 50);
    CHECK(harness.window.end() == 101);
    CHECK(harness.window.messages().back().message_hash == 100);

    // A live arrival while already at the newest end evicts the oldest row,
    // rather than allowing the deque and row map to grow together.
    CHECK(harness.liveArrival());
    harness.checkCounts();
    CHECK(harness.window.size() == 50);
    CHECK(harness.window.messages().back().message_hash == 101);
    CHECK(harness.stored.size() == 102);
}

void skippedMetadataPreservesReadableHistory() {
    beginTest();
    Harness harness;
    harness.window.clear();
    harness.live_rows.clear();
    harness.skipped.insert(98);
    harness.window.reset(100, 51);
    for (std::size_t i = 49; i < 100; ++i) {
        harness.pushBack(harness.stored[i]);
    }
    harness.window.set_range(49, 100, 100);
    harness.checkCounts();
    CHECK(harness.window.size() == 50);

    CHECK(harness.olderPage(2));
    CHECK(harness.window.start() == 47);
    CHECK(harness.window.end() == 97);
    harness.checkCounts();

    CHECK(harness.newerPage(3));
    harness.checkCounts();
    CHECK(harness.window.start() == 49);
    CHECK(harness.window.end() == 100);
    int row = -1;
    CHECK(harness.window.find_row(97, row));
    CHECK(!harness.window.find_row(98, row));
    CHECK(harness.window.find_row(99, row));
    CHECK(harness.stored.size() == 100);
}

void storageRetentionBoundsLiveIndex() {
    beginTest();
    Harness harness;
    for (int i = 0; i < 900; ++i) {
        harness.liveArrivalBounded(256);
    }
    std::cout << "retention: arrivals=1000 stored=" << harness.retained.size()
              << " ui_index=" << harness.stored.size()
              << " window_all=" << harness.window.all_count()
              << " live_rows=" << harness.live_rows.size()
              << " deque=" << harness.window.size()
              << " hash_map=" << harness.window.row_count() << '\n';
    CHECK(harness.retained.size() == 256);
    CHECK(harness.stored.size() == 256);
    CHECK(harness.window.all_count() == 256);
    CHECK(harness.window.size() == 50);
    CHECK(harness.window.row_count() == 50);
    harness.checkCounts();
    for (std::size_t hash : harness.evicted_hashes) {
        CHECK(!harness.window.rows().count(hash));
        for (const auto& item : harness.window.messages()) {
            CHECK(item.message_hash != hash);
        }
    }

    // Page into older history, then arrive once at the storage cap. The
    // surviving anchor row remains available for ChatScreen's scroll restore.
    for (int page = 0; page < 5; ++page) {
        CHECK(harness.olderPage());
    }
    const std::size_t anchor = harness.window.messages().back().message_hash;
    CHECK(!harness.liveArrivalBounded(256));
    int row = -1;
    CHECK(harness.window.find_row(anchor, row));
    harness.checkCounts();
    CHECK(harness.stored.size() == harness.retained.size());

    // Continue arriving while paged away from the live end. Eventually the
    // old rendered rows are evicted, but the retained index remains usable and
    // paging toward the newest end restores the live tail.
    for (int i = 0; i < 300; ++i) {
        harness.liveArrivalBounded(256);
        harness.checkCounts();
    }
    CHECK(harness.stored.size() == 256);
    CHECK(harness.retained.size() == 256);
    while (!harness.window.at_newest()) {
        CHECK(harness.newerPage());
        harness.checkCounts();
    }
    CHECK(harness.window.messages().back().message_hash ==
          harness.stored.back().message_hash);
    for (std::size_t hash : harness.evicted_hashes) {
        CHECK(!harness.window.rows().count(hash));
    }
}

void newestPageReadRequiresCompleteRender() {
    beginTest();
    Harness harness;
    harness.window.clear();
    harness.live_rows.clear();
    harness.skipped.insert(98);
    harness.window.reset(100, 0);
    harness.window.set_range(97, 97, 100);
    harness.window.beginNewestPage(97, 100);

    // The first batch contains an invalid entry; the final valid batch must
    // not make the page look completely rendered.
    harness.commitReverseBatch(97, 99);
    harness.commitReverseBatch(99, 100);
    CHECK(harness.window.at_newest());
    CHECK(harness.window.messages().back().message_hash == 99);
    CHECK(!harness.window.isNewestPageRendered());

    // A valid page remains incomplete until its final batch arrives, then a
    // live arrival extends the already-complete newest page.
    harness.skipped.clear();
    harness.window.clear();
    harness.live_rows.clear();
    harness.window.reset(100, 0);
    harness.window.set_range(97, 97, 100);
    harness.window.beginNewestPage(97, 100);
    harness.commitReverseBatch(97, 99);
    CHECK(!harness.window.isNewestPageRendered());
    harness.commitReverseBatch(99, 100);
    CHECK(harness.window.isNewestPageRendered());
    CHECK(harness.liveArrival());
    CHECK(harness.window.isNewestPageRendered());
}

void newestPageReloadFailureClearsRenderedBit() {
    beginTest();
    Harness harness;
    harness.window.reset(100, 0);
    harness.window.set_range(90, 90, 100);
    harness.window.beginNewestPage(90, 100);
    harness.commitReverseBatch(90, 100);
    CHECK(harness.window.isNewestPageRendered());

    // Reload the same requested range after a successful render. A missing
    // intermediate metadata row must clear its earlier successful bit.
    std::vector<size_t> hashes;
    std::vector<size_t> indices;
    std::vector<Item> rendered;
    for (std::size_t i = 90; i < 100; ++i) {
        hashes.push_back(harness.stored[i].message_hash);
        indices.push_back(i);
        if (i != 95) {
            rendered.push_back(harness.stored[i]);
        }
    }
    harness.window.recordRenderedBatch(hashes, indices, rendered);
    CHECK(!harness.window.isNewestPageRendered());

    // A later successful reload can restore the page without resetting the
    // requested range or forgetting the other batches.
    rendered.clear();
    for (std::size_t i = 90; i < 100; ++i) {
        rendered.push_back(harness.stored[i]);
    }
    harness.window.recordRenderedBatch(hashes, indices, rendered);
    CHECK(harness.window.isNewestPageRendered());
    harness.checkCounts();
}

void newestPageTrackingAcrossReversePages() {
    beginTest();
    for (int invalid = 0; invalid < 2; ++invalid) {
        Harness harness;
        harness.window.clear();
        harness.live_rows.clear();
        harness.skipped.clear();
        harness.window.reset(100, 0);
        harness.window.set_range(90, 90, 100);
        harness.window.beginNewestPage(90, 95);
        if (invalid) {
            harness.skipped.insert(91);
        }
        harness.commitReverseBatch(90, 92);
        harness.commitReverseBatch(92, 94);
        harness.commitReverseBatch(94, 95);

        // A later page must not reset and forget the earlier missing row.
        harness.window.beginNewestPage(95, 100);
        harness.commitReverseBatch(95, 97);
        harness.commitReverseBatch(97, 99);
        harness.commitReverseBatch(99, 100);
        CHECK(harness.window.at_newest());
        CHECK(harness.window.messages().back().message_hash == 99);
        if (invalid) {
            CHECK(!harness.window.isNewestPageRendered());
        } else {
            CHECK(harness.window.isNewestPageRendered());
        }
        harness.checkCounts();
    }
}

void newestPageTrackingHandlesRetention() {
    beginTest();
    for (int invalid = 0; invalid < 2; ++invalid) {
        Harness harness(10);
        harness.window.clear();
        harness.live_rows.clear();
        harness.skipped.clear();
        if (invalid) {
            harness.skipped.insert(8);
        }
        for (std::size_t i = 0; i < 10; ++i) {
            harness.pushBack(harness.stored[i]);
        }
        harness.window.set_range(0, 10, 10);
        harness.window.beginNewestPage(0, 10);
        CHECK(harness.window.isNewestPageRendered() == !invalid);

        // Six oldest hashes are evicted, intersecting the requested page at
        // its oldest end. Tracking must shift, not disable or forget a
        // surviving invalid row.
        CHECK(harness.liveArrivalBounded(5));
        CHECK(harness.window.all_count() == 5);
        if (invalid) {
            CHECK(!harness.window.isNewestPageRendered());
        } else {
            CHECK(harness.window.isNewestPageRendered());
        }
        harness.checkCounts();
    }
}

void newestPageTrackingSurvivesEmptyRecovery() {
    beginTest();
    for (int invalid = 0; invalid < 2; ++invalid) {
        Harness harness(20);
        harness.window.clear();
        harness.live_rows.clear();
        harness.skipped.clear();
        harness.window.reset(20, 0);
        harness.window.set_range(5, 5, 20);
        harness.window.beginNewestPage(5, 10);
        if (invalid) {
            harness.skipped.insert(6);
        }

        // An arrival while paged away and an empty reverse recovery has no
        // eviction. It must not disarm the active page sequence.
        CHECK(!harness.liveArrival());
        CHECK(harness.window.newestPageTracking());
        std::size_t recovery_end = 0;
        CHECK(harness.window.replacement_page(10, &recovery_end));
        CHECK(recovery_end == 15);
        harness.window.beginNewestPage(harness.window.end(), recovery_end);
        for (std::size_t start = 5; start < recovery_end; start += 2) {
            harness.commitReverseBatch(start, start + 2 < recovery_end ? start + 2 : recovery_end);
        }
        harness.window.beginNewestPage(15, 21);
        for (std::size_t start = 15; start < 21; start += 2) {
            harness.commitReverseBatch(start, start + 2 < 21 ? start + 2 : 21);
        }
        CHECK(harness.window.at_newest());
        CHECK(harness.window.messages().back().message_hash == 20);
        if (invalid) {
            CHECK(!harness.window.isNewestPageRendered());
        } else {
            CHECK(harness.window.isNewestPageRendered());
        }
        harness.checkCounts();
    }
}

void coldOpenArrivalRetriesAfterRepeatedArrivals() {
    beginTest();
    Harness harness;
    harness.beginColdOpenFill();
    CHECK(harness.fill_active);
    CHECK(harness.window.start() == 97);
    CHECK(harness.fill_target == 90);

    harness.captureForwardBatch(2);
    CHECK(harness.loading_more);
    CHECK(!harness.liveArrivalWithFill(0, false));
    CHECK(harness.fill_active);
    CHECK(harness.resume_newest_forward_fill);
    CHECK(!harness.liveArrivalWithFill(0, false));
    CHECK(harness.generation == 2);

    // Both arrivals invalidate the originally captured batch. The replacement
    // batches must start from the current window boundary, not the stale one.
    CHECK(!harness.commitPendingForwardBatch());
    CHECK(!harness.loading_more);
    harness.drainForwardFill();
    CHECK(harness.window.start() == 90);
    CHECK(harness.window.isNewestPageRendered());
    CHECK(!harness.resume_newest_forward_fill);
    harness.checkCounts();

    // Off-screen arrivals do not acknowledge read; a later visible arrival
    // does so only after the newly requested row has also rendered.
    CHECK(!harness.liveArrivalWithFill(0, false));
    CHECK(harness.liveArrivalWithFill(0, true));
    harness.checkCounts();
}

void coldOpenArrivalBetweenBatchesRetries() {
    beginTest();
    Harness harness;
    harness.beginColdOpenFill();
    CHECK(!harness.liveArrivalWithFill(0, false));
    CHECK(harness.fill_active);
    CHECK(!harness.loading_more);
    CHECK(harness.resume_newest_forward_fill);
    harness.drainForwardFill();
    CHECK(harness.window.start() == 90);
    CHECK(harness.window.isNewestPageRendered());
    harness.checkCounts();
}

void coldOpenRetentionAdjustsRetryTarget() {
    beginTest();
    Harness harness;
    harness.beginColdOpenFill();
    harness.captureForwardBatch(2);
    CHECK(!harness.liveArrivalWithFill(100, false));
    CHECK(harness.fill_target == 89);
    CHECK(harness.window.start() == 96);
    CHECK(!harness.liveArrivalWithFill(100, false));
    CHECK(harness.fill_target == 88);
    CHECK(harness.window.start() == 95);
    CHECK(!harness.commitPendingForwardBatch());
    harness.drainForwardFill();
    CHECK(harness.window.start() == 88);
    CHECK(harness.window.isNewestPageRendered());
    harness.checkCounts();
}

void committedInvalidMetadataKeepsNewestPageUnread() {
    beginTest();
    Harness harness;
    harness.beginColdOpenFill();
    harness.skipped.insert(96);
    harness.captureForwardBatch(2);
    CHECK(harness.commitPendingForwardBatch());
    CHECK(harness.window.start() == 95);
    CHECK(!harness.window.isNewestPageRendered());

    // The next batch is cancelled by an arrival. Retrying the older boundary
    // must not turn the already committed invalid row into a readable page.
    harness.captureForwardBatch(2);
    CHECK(!harness.liveArrivalWithFill(0, false));
    CHECK(!harness.commitPendingForwardBatch());
    harness.drainForwardFill();
    CHECK(harness.window.start() == 90);
    CHECK(!harness.window.isNewestPageRendered());
    CHECK(!harness.liveArrivalWithFill(0, true));
    harness.checkCounts();
}

void unreadableNewestInitialPageIsNotRendered() {
    beginTest();
    Harness harness;
    harness.window.reset(100, 0);
    harness.window.set_range(97, 97, 100);
    harness.skipped.insert(99);
    for (std::size_t i = 97; i < 99; ++i) {
        harness.pushBack(harness.stored[i]);
    }

    std::vector<std::size_t> hashes;
    std::vector<std::size_t> indices;
    std::vector<Item> rendered;
    for (std::size_t i = 97; i < 100; ++i) {
        hashes.push_back(harness.stored[i].message_hash);
        indices.push_back(i);
        if (i != 99) {
            rendered.push_back(harness.stored[i]);
        }
    }
    harness.window.beginNewestPage(97, 100);
    harness.window.recordRenderedBatch(hashes, indices, rendered);
    harness.window.set_range(97, 100, 100);

    CHECK(harness.window.at_newest());
    CHECK(harness.window.messages().back().history_index == 98);
    CHECK(!harness.window.isNewestPageRendered());

    // Reopening with unchanged hashes must re-gather instead of returning the
    // cached incomplete page. Once metadata is readable, retrying the same
    // requested batch must restore the complete newest-page state.
    harness.skipped.clear();
    harness.pushBack(harness.stored[99]);
    rendered.push_back(harness.stored[99]);
    harness.window.recordRenderedBatch(hashes, indices, rendered);
    CHECK(harness.window.isNewestPageRendered());
}

void coldOpenFillStopsBeforeEvictingWhenWindowFull() {
    beginTest();
    Harness harness;
    harness.beginColdOpenFill();
    harness.captureForwardBatch(2);

    // Sustained visible arrivals fill the bounded window while the original
    // batch is in flight. The retry must stop without creating range gaps.
    for (int i = 0; i < 60; ++i) {
        CHECK(!harness.liveArrivalWithFill(0, true));
    }
    CHECK(harness.window.size() == harness.window.capacity());
    CHECK(harness.window.at_newest());
    CHECK(harness.fill_active);
    CHECK(!harness.commitPendingForwardBatch());
    CHECK(!harness.loading_more);
    harness.drainForwardFill();
    CHECK(!harness.fill_active);
    CHECK(harness.window.at_newest());
    CHECK(harness.window.start() > harness.fill_target);
    CHECK(harness.window.size() == harness.window.capacity());
    for (std::size_t i = 0; i < harness.window.messages().size(); ++i) {
        CHECK(harness.window.messages()[i].history_index ==
              harness.window.start() + i);
    }
    CHECK(harness.window.isNewestPageRendered());
    CHECK(harness.deferred_read_callbacks == 1);
    harness.checkCounts();
}

void coldOpenFillStopsWhenBatchExceedsFreeCapacity() {
    beginTest();
    Harness harness;
    harness.beginColdOpenFill();
    for (int i = 0; i < 46; ++i) {
        CHECK(!harness.liveArrivalWithFill(0, false));
    }
    CHECK(harness.window.size() == 49);
    CHECK(harness.window.at_newest());
    harness.captureForwardBatch(2);
    CHECK(harness.commitPendingForwardBatch());
    CHECK(!harness.fill_active);
    CHECK(harness.window.at_newest());
    CHECK(harness.window.size() == 49);
    CHECK(harness.window.start() == 97);
    for (std::size_t i = 0; i < harness.window.messages().size(); ++i) {
        CHECK(harness.window.messages()[i].history_index ==
              harness.window.start() + i);
    }
    CHECK(harness.window.isNewestPageRendered());
    CHECK(harness.deferred_read_callbacks == 0);
    harness.checkCounts();
}

void visibleIncompleteArrivalAcknowledgesAfterFill() {
    beginTest();
    Harness harness;
    harness.beginColdOpenFill();
    harness.captureForwardBatch(2);
    CHECK(!harness.liveArrivalWithFill(0, true));
    CHECK(harness.deferred_newest_read);
    CHECK(harness.deferred_read_callbacks == 0);
    CHECK(!harness.commitPendingForwardBatch());
    CHECK(!harness.loading_more);
    harness.drainForwardFill();
    CHECK(harness.window.isNewestPageRendered());
    CHECK(harness.deferred_read_callbacks == 1);
    CHECK(!harness.deferred_newest_read);
    harness.checkCounts();
}

void deferredReadRequiresVisibleViewportAndRoute() {
    beginTest();
    for (int mode = 0; mode < 3; ++mode) {
        Harness harness;
        harness.beginColdOpenFill();
        harness.captureForwardBatch(2);
        const bool visible = mode != 0;
        CHECK(!harness.liveArrivalWithFill(0, visible));
        if (mode == 0) {
            CHECK(!harness.deferred_newest_read);
        } else {
            CHECK(harness.deferred_newest_read);
        }
        if (mode == 1) {
            harness.viewport_at_bottom = false;
        } else if (mode == 2) {
            harness.route_visible = false;
        }
        CHECK(!harness.commitPendingForwardBatch());
        CHECK(!harness.loading_more);
        harness.drainForwardFill();
        CHECK(harness.window.isNewestPageRendered());
        CHECK(harness.deferred_read_callbacks == 0);
        harness.checkCounts();
    }
}

void staleTickCannotStopReplacementReversePage() {
    beginTest();
    Harness harness;
    harness.window.clear();
    harness.live_rows.clear();
    harness.skipped.clear();
    harness.window.reset(100, 0);
    harness.window.set_range(90, 90, 100);
    harness.window.beginNewestPage(90, 95);
    harness.commitReverseBatch(90, 95);
    CHECK(harness.window.end() == 95);
    CHECK(!harness.window.at_newest());

    harness.fill_target = 80;
    harness.fill_reverse = false;
    harness.fill_active = true;
    harness.keep_bottom = false;
    harness.resume_newest_forward_fill = false;
    harness.generation = 0;
    harness.clearPending();
    harness.captureForwardBatch(2);
    const std::size_t tick_generation = harness.generation;
    const bool tick_reverse = harness.fill_reverse;

    // An off-newest arrival cancels the forward fill. User paging then arms a
    // reverse replacement, which must not be stopped by the old forward tick.
    CHECK(!harness.liveArrivalWithFill(0, false));
    CHECK(!harness.fill_active);
    harness.resume_newest_forward_fill = true;
    harness.userReversePage();
    CHECK(!harness.resume_newest_forward_fill);
    const std::size_t replacement_target = harness.fill_target;
    CHECK(!harness.commitPendingForwardBatch());
    harness.finishForwardTick(tick_generation, tick_reverse);
    CHECK(harness.fill_active);
    CHECK(harness.fill_reverse);
    CHECK(harness.fill_target == replacement_target);
    CHECK(harness.bottom_scrolls == 0);
    harness.checkCounts();
}

void scrollDecisionRequiresUserVisibleNewestPage() {
    beginTest();
    const auto programmatic = makeChatScrollDecision(false, false, true, false, false, true);
    CHECK(!programmatic.acknowledge_read);
    CHECK(!programmatic.load_older);
    CHECK(!programmatic.load_newer);

    const auto offscreen = makeChatScrollDecision(true, false, false, false, false, true);
    CHECK(!offscreen.acknowledge_read);

    const auto incomplete = makeChatScrollDecision(true, false, true, false, false, false);
    CHECK(!incomplete.acknowledge_read);
}

void scrollDecisionHandlesSimultaneousEdges() {
    beginTest();
    const auto both = makeChatScrollDecision(true, true, true, true, false, true);
    CHECK(both.acknowledge_read);
    CHECK(both.load_older);
    CHECK(!both.load_newer);

    const auto both_with_newer = makeChatScrollDecision(true, true, true, true, true, true);
    CHECK(both_with_newer.acknowledge_read);
    CHECK(both_with_newer.load_older);
    CHECK(!both_with_newer.load_newer);

    const auto incomplete = makeChatScrollDecision(true, true, true, true, false, false);
    CHECK(!incomplete.acknowledge_read);
    CHECK(incomplete.load_older);

    const auto bottom_only = makeChatScrollDecision(true, false, true, false, true, false);
    CHECK(!bottom_only.acknowledge_read);
    CHECK(!bottom_only.load_older);
    CHECK(bottom_only.load_newer);
}

void peerSwitchAndStatusLookup() {
    beginTest();
    Harness harness;
    CHECK(harness.olderPage());
    harness.checkCounts();

    int row = -1;
    CHECK(harness.window.find_row(90, row));
    CHECK(row == 91);
    for (auto& item : harness.window.messages()) {
        if (item.message_hash == 90) {
            item.delivered = true;
        }
    }
    CHECK(harness.window.find_row(90, row));

    harness.stored.assign(100, Item{0, 0, false});
    for (std::size_t i = 0; i < harness.stored.size(); ++i) {
        harness.stored[i].message_hash = i + 1000;
        harness.stored[i].history_index = i;
    }
    harness.window.clear();
    harness.live_rows.clear();
    harness.resetNewest();
    harness.checkCounts();
    CHECK(harness.window.all_count() == 100);
    CHECK(harness.window.size() == 3);
    CHECK(harness.window.messages().front().message_hash == 1097);
    CHECK(!harness.window.find_row(90, row));
}

}  // namespace

int main() {
    repeatedOlderPagesAndReturnToNewest();
    liveArrivalDuringPagingStaysBounded();
    skippedMetadataPreservesReadableHistory();
    newestPageReadRequiresCompleteRender();
    newestPageReloadFailureClearsRenderedBit();
    newestPageTrackingAcrossReversePages();
    newestPageTrackingHandlesRetention();
    newestPageTrackingSurvivesEmptyRecovery();
    coldOpenArrivalRetriesAfterRepeatedArrivals();
    coldOpenArrivalBetweenBatchesRetries();
    coldOpenRetentionAdjustsRetryTarget();
    committedInvalidMetadataKeepsNewestPageUnread();
    unreadableNewestInitialPageIsNotRendered();
    coldOpenFillStopsBeforeEvictingWhenWindowFull();
    coldOpenFillStopsWhenBatchExceedsFreeCapacity();
    visibleIncompleteArrivalAcknowledgesAfterFill();
    deferredReadRequiresVisibleViewportAndRoute();
    staleTickCannotStopReplacementReversePage();
    scrollDecisionRequiresUserVisibleNewestPage();
    scrollDecisionHandlesSimultaneousEdges();
    storageRetentionBoundsLiveIndex();
    peerSwitchAndStatusLookup();
    std::cout << "chat window: " << tests_run << " tests passed, 0 failed\n";
    return 0;
}
