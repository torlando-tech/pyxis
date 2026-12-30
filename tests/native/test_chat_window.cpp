#include "ChatWindow.h"

#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace {

using Pyxis::Chat::ChatWindow;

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
        if (retained.size() > retention) {
            evicted_hashes.insert(retained.front().message_hash);
            retained.erase(retained.begin());
        }

        std::vector<int> evicted_rows;
        std::size_t evicted_count = 0;
        const bool was_newest = window.history_appended(
            retention, &evicted_count, &evicted_rows);
        if (evicted_count > 0) {
            stored.erase(stored.begin(), stored.begin() + evicted_count);
            for (auto& old : stored) {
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
    const std::vector<std::size_t> requested{97, 98, 99};

    Harness harness;
    harness.window.clear();
    harness.live_rows.clear();
    harness.skipped.insert(98);
    harness.window.reset(100, 97);
    std::vector<Item> rendered;
    for (std::size_t i = 97; i < 100; ++i) {
        if (!harness.skipped.count(i)) {
            harness.pushBack(harness.stored[i]);
            rendered.push_back(harness.stored[i]);
        }
    }
    harness.window.set_range(97, 100, 100);
    CHECK(harness.window.at_newest());
    CHECK(harness.window.messages().back().message_hash == 99);
    CHECK(!harness.window.isNewestPageRendered(requested, rendered));

    harness.skipped.clear();
    harness.window.clear();
    harness.live_rows.clear();
    harness.window.reset(100, 97);
    rendered.clear();
    for (std::size_t i = 97; i < 100; ++i) {
        harness.pushBack(harness.stored[i]);
        rendered.push_back(harness.stored[i]);
    }
    harness.window.set_range(97, 100, 100);
    CHECK(harness.window.isNewestPageRendered(requested, rendered));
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
    storageRetentionBoundsLiveIndex();
    peerSwitchAndStatusLookup();
    std::cout << "chat window: " << tests_run << " tests passed, 0 failed\n";
    return 0;
}
