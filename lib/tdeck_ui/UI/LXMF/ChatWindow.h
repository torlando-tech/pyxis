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
        ++_all_count;
        if (was_newest) {
            ++_end;
        }

        size_t evicted = 0;
        if (_all_count > retention) {
            evicted = _all_count - retention;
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
    bool push_front(const Item& item, Row row, Row* evicted_row = nullptr) {
        if (_capacity == 0) {
            return false;
        }
        bool evicted = false;
        if (_messages.size() >= _capacity) {
            evicted = true;
            auto it = _rows.find(_messages.back().message_hash);
            if (it != _rows.end()) {
                if (evicted_row) {
                    *evicted_row = it->second;
                }
                _rows.erase(it);
            } else if (evicted_row) {
                *evicted_row = Row{};
            }
            const size_t evicted_index = _messages.back().history_index;
            _messages.pop_back();
            // The next newer page must start at the actual removed row, not
            // merely one slot back; intervening metadata may be missing.
            _end = evicted_index;
        }
        _messages.push_front(item);
        _rows[item.message_hash] = row;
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

    // True only when every requested hash has a valid rendered item and the
    // newest requested row is present in the bounded window.
    bool isNewestPageRendered(const std::vector<Key>& requested,
                              const std::vector<Item>& rendered_items) const {
        if (requested.empty() || rendered_items.size() != requested.size() ||
            _messages.empty()) {
            return false;
        }
        for (size_t i = 0; i < requested.size(); ++i) {
            if (rendered_items[i].message_hash != requested[i]) {
                return false;
            }
        }
        return _messages.back().message_hash == requested.back();
    }

    Messages& messages() { return _messages; }
    const Messages& messages() const { return _messages; }
    Rows& rows() { return _rows; }
    const Rows& rows() const { return _rows; }

private:
    size_t _capacity;
    size_t _all_count;
    size_t _start;
    size_t _end;
    Messages _messages;
    Rows _rows;
};

}  // namespace Chat
}  // namespace Pyxis

#endif  // PYXIS_CHAT_WINDOW_H
