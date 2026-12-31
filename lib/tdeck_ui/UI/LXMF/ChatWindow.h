#ifndef PYXIS_CHAT_WINDOW_H
#define PYXIS_CHAT_WINDOW_H

#include <stddef.h>

#include <deque>
#include <map>
#include <type_traits>
#include <utility>
#include <vector>

namespace Pyxis {
namespace Chat {

static const size_t MAX_WINDOW_MESSAGES = 50;

struct ChatScrollDecision {
    bool acknowledge_read;
    bool load_older;
    bool load_newer;
};

// Pure scroll policy shared by the LVGL callback and native behavioral tests.
// Read acknowledgement is independent of older paging, so a viewport that is
// simultaneously at both edges can acknowledge the newest row and still page.
inline ChatScrollDecision makeChatScrollDecision(
    bool user_driven, bool at_top, bool at_bottom,
    bool has_older, bool has_newer, bool newest_page_rendered) {
    const bool load_older = at_top && has_older;
    return {
        user_driven && at_bottom && newest_page_rendered,
        load_older,
        !load_older && at_bottom && has_newer,
    };
}

// UI-independent bounded window for rendered chat rows. The deque and row map
// are changed together; the range describes the corresponding positions in
// the conversation's complete hash index. Full stored history is not owned or
// truncated by this class.
template <typename Item, typename Row>
class ChatWindow {
public:
    using Key = typename std::remove_cv<
        typename std::remove_reference<decltype(std::declval<Item>().message_hash)>::type
    >::type;
    using Messages = std::deque<Item>;
    using Rows = std::map<Key, Row>;

    ChatWindow() : ChatWindow(MAX_WINDOW_MESSAGES) {}

    explicit ChatWindow(size_t capacity)
        : _capacity(capacity), _all_count(0), _start(0), _end(0) {}

    void clear() {
        clear_rows();
        _all_count = 0;
        _start = 0;
        _end = 0;
    }

    void clear_rows() {
        _messages.clear();
        _rows.clear();
        clearNewestPageTracking();
    }

    // Start with a newest window. The caller can set the exact range later if
    // metadata loading skipped any entries.
    void reset(size_t all_count, size_t initial_count) {
        clear_rows();
        _all_count = all_count;
        _end = all_count;
        _start = initial_count >= all_count ? 0 : all_count - initial_count;
    }

    void set_range(size_t start, size_t end, size_t all_count) {
        if (all_count != _all_count) {
            clearNewestPageTracking();
        }
        _start = start;
        _end = end;
        _all_count = all_count;
    }

    // Add one hash to the complete history, evicting the oldest hashes when
    // the storage-backed index exceeds retention. Returns whether the rendered
    // window was already at the newest end; only that case extends its range.
    // Any rendered rows belonging to evicted hashes are removed from both the
    // deque and row map and returned to the caller for LVGL deletion.
    bool history_appended(size_t retention, size_t* evicted_count = nullptr,
                          std::vector<Row>* evicted_rows = nullptr) {
        const bool was_newest = at_newest();
        const bool extend_newest_page =
            was_newest && _newest_page_tracking &&
            _newest_page_end == _all_count;

        ++_all_count;
        if (was_newest) {
            ++_end;
        }
        if (_newest_page_tracking) {
            resizePageBits(_all_count);
        }
        if (extend_newest_page) {
            // Include the new hash in the active newest-page request. Its
            // rendered bit stays false until the live row is actually pushed.
            _newest_page_end = _all_count;
            _newest_page_requested[_all_count - 1] = true;
        }

        size_t evicted = 0;
        if (_all_count > retention) {
            evicted = _all_count - retention;
            if (_newest_page_tracking) {
                if (_newest_page_end <= evicted) {
                    // All requested indices were evicted. ChatScreen re-arms
                    // a fresh page on the next live arrival or recovery page.
                    _newest_page_tracking = false;
                    _newest_page_end = 0;
                } else {
                    _newest_page_end -= evicted;
                }
            }
            erasePageBits(evicted);
            for (auto it = _messages.begin(); it != _messages.end();) {
                if (it->history_index < evicted) {
                    auto row_it = _rows.find(it->message_hash);
                    if (row_it != _rows.end()) {
                        if (evicted_rows) {
                            evicted_rows->push_back(row_it->second);
                        }
                        _rows.erase(row_it);
                    }
                    it = _messages.erase(it);
                } else {
                    it->history_index -= evicted;
                    ++it;
                }
            }
            _start = _start > evicted ? _start - evicted : 0;
            _end = _end > evicted ? _end - evicted : 0;
            _all_count -= evicted;
            if (!_newest_page_tracking) {
                clearNewestPageTracking();
            } else {
                resizePageBits(_all_count);
            }
        }
        if (evicted_count) {
            *evicted_count = evicted;
        }
        return was_newest;
    }

    // Describe a bounded newer page when retention has removed every rendered
    // row but the complete index still has retained messages. The caller owns
    // scheduling and metadata loading; the complete index is not changed.
    bool replacement_page(size_t page_size, size_t* end) const {
        if (page_size == 0 || !_messages.empty() || _all_count == 0 ||
            _end >= _all_count) {
            return false;
        }
        const size_t remaining = _all_count - _end;
        *end = remaining > page_size ? _end + page_size : _all_count;
        return true;
    }

    // Prepending evicts the newest rendered row when full. Appending evicts
    // the oldest rendered row when full. The returned row belongs to the
    // eviction and remains owned by the caller (for example, an LVGL object).
    // Prepending normally evicts the newest row for older-history paging. A
    // cold-open newest-page fill instead evicts the oldest row so its live end
    // remains at newest and later arrivals can extend the request.
    bool push_front(const Item& item, Row row, Row* evicted_row = nullptr,
                    bool evict_oldest = false) {
        if (_capacity == 0) {
            return false;
        }
        bool evicted = false;
        if (_messages.size() >= _capacity) {
            evicted = true;
            auto& victim = evict_oldest ? _messages.front() : _messages.back();
            auto it = _rows.find(victim.message_hash);
            if (it != _rows.end()) {
                if (evicted_row) {
                    *evicted_row = it->second;
                }
                _rows.erase(it);
            } else if (evicted_row) {
                *evicted_row = Row{};
            }
            const size_t evicted_index = victim.history_index;
            if (evict_oldest) {
                _messages.pop_front();
                _start = evicted_index + 1;
            } else {
                _messages.pop_back();
                // The next newer page must start at the actual removed row, not
                // merely one slot back; intervening metadata may be missing.
                _end = evicted_index;
            }
        }
        _messages.push_front(item);
        _rows[item.message_hash] = row;
        markRendered(item.history_index);
        return evicted;
    }

    bool push_back(const Item& item, Row row, Row* evicted_row = nullptr) {
        if (_capacity == 0) {
            return false;
        }
        bool evicted = false;
        if (_messages.size() >= _capacity) {
            evicted = true;
            auto it = _rows.find(_messages.front().message_hash);
            if (it != _rows.end()) {
                if (evicted_row) {
                    *evicted_row = it->second;
                }
                _rows.erase(it);
            } else if (evicted_row) {
                *evicted_row = Row{};
            }
            const size_t evicted_index = _messages.front().history_index;
            _messages.pop_front();
            // Keep the boundary immediately after the actual removed row.
            _start = evicted_index + 1;
        }
        _messages.push_back(item);
        _rows[item.message_hash] = row;
        markRendered(item.history_index);
        return evicted;
    }

    bool find_row(const Key& key, Row& row) const {
        auto it = _rows.find(key);
        if (it == _rows.end()) {
            return false;
        }
        row = it->second;
        return true;
    }

    size_t capacity() const { return _capacity; }
    size_t size() const { return _messages.size(); }
    size_t row_count() const { return _rows.size(); }
    size_t start() const { return _start; }
    size_t end() const { return _end; }
    size_t all_count() const { return _all_count; }
    bool at_newest() const { return _end == _all_count; }

    // Start or extend the exact hash ranges requested for read tracking. A
    // fresh sequence seeds only rows currently in the window; an active
    // sequence retains earlier requested indices so skipped metadata cannot
    // be forgotten while a later reverse page reaches the newest end.
    void beginNewestPage(size_t start, size_t end) {
        if (start >= end || end > _all_count) {
            clearNewestPageTracking();
            return;
        }
        const bool fresh = !_newest_page_tracking;
        if (fresh) {
            _newest_page_tracking = true;
            _newest_page_requested.assign(_all_count, false);
            _newest_page_rendered.assign(_all_count, false);
        } else {
            resizePageBits(_all_count);
        }
        for (size_t index = start; index < end; ++index) {
            _newest_page_requested[index] = true;
        }
        if (fresh || end > _newest_page_end) {
            _newest_page_end = end;
        }
        for (const auto& item : _messages) {
            markRendered(item.history_index);
        }
    }

    // Record one committed metadata batch. Valid items clear the rendered bit;
    // requested hashes without a valid item remain false, even if a later
    // batch succeeds. This is deliberately batch-based rather than a check of
    // only the rows currently left in the bounded window.
    void recordRenderedBatch(const std::vector<Key>& requested_hashes,
                             const std::vector<size_t>& requested_indices,
                             const std::vector<Item>& rendered_items) {
        if (!_newest_page_tracking) {
            return;
        }
        if (requested_hashes.size() != requested_indices.size()) {
            clearNewestPageTracking();
            return;
        }
        resizePageBits(_all_count);
        for (size_t n = 0; n < requested_indices.size(); ++n) {
            const size_t index = requested_indices[n];
            if (index >= _all_count) {
                clearNewestPageTracking();
                return;
            }
            // Forward paging can request older hashes while a newest-page
            // sequence is active. Only this sequence's requested indices
            // participate in read acknowledgement.
            if (!_newest_page_requested[index]) {
                continue;
            }
            bool rendered = false;
            for (const auto& item : rendered_items) {
                if (item.history_index == index &&
                    item.message_hash == requested_hashes[n]) {
                    rendered = true;
                    break;
                }
            }
            if (rendered) {
                _newest_page_rendered[index] = true;
            }
        }
    }

    bool isNewestPageRendered() const {
        if (!_newest_page_tracking || _newest_page_end != _all_count ||
            !at_newest() || _messages.empty() ||
            _messages.back().history_index + 1 != _all_count ||
            _newest_page_requested.size() != _all_count ||
            _newest_page_rendered.size() != _all_count) {
            return false;
        }
        bool any_requested = false;
        for (size_t index = 0; index < _all_count; ++index) {
            if (!_newest_page_requested[index]) {
                continue;
            }
            any_requested = true;
            if (!_newest_page_rendered[index]) {
                return false;
            }
        }
        return any_requested;
    }

    bool newestPageTracking() const { return _newest_page_tracking; }

    Messages& messages() { return _messages; }
    const Messages& messages() const { return _messages; }
    Rows& rows() { return _rows; }
    const Rows& rows() const { return _rows; }

private:
    void markRendered(size_t index) {
        if (!_newest_page_tracking) {
            return;
        }
        if (index >= _newest_page_rendered.size()) {
            _newest_page_rendered.resize(index + 1, false);
        }
        _newest_page_rendered[index] = true;
    }

    void resizePageBits(size_t count) {
        if (_newest_page_requested.size() != count) {
            _newest_page_requested.resize(count, false);
        }
        if (_newest_page_rendered.size() != count) {
            _newest_page_rendered.resize(count, false);
        }
    }

    void erasePageBits(size_t evicted) {
        if (evicted < _newest_page_requested.size()) {
            _newest_page_requested.erase(
                _newest_page_requested.begin(),
                _newest_page_requested.begin() + evicted);
        } else {
            _newest_page_requested.clear();
        }
        if (evicted < _newest_page_rendered.size()) {
            _newest_page_rendered.erase(
                _newest_page_rendered.begin(),
                _newest_page_rendered.begin() + evicted);
        } else {
            _newest_page_rendered.clear();
        }
    }

    void clearNewestPageTracking() {
        _newest_page_tracking = false;
        _newest_page_end = 0;
        _newest_page_requested.clear();
        _newest_page_rendered.clear();
    }

    size_t _capacity;
    size_t _all_count;
    size_t _start;
    size_t _end;
    Messages _messages;
    Rows _rows;
    size_t _newest_page_end = 0;
    bool _newest_page_tracking = false;
    std::vector<bool> _newest_page_requested;
    std::vector<bool> _newest_page_rendered;
};

}  // namespace Chat
}  // namespace Pyxis

#endif  // PYXIS_CHAT_WINDOW_H
