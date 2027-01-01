// Copyright (c) 2024 microReticulum contributors
// SPDX-License-Identifier: MIT

#include "ChatScreen.h"
#include "Theme.h"

#ifdef ARDUINO

#include <algorithm>

#include <microReticulum/Log.h>
#include <microReticulum/Identity.h>
#include "../LVGL/LVGLInit.h"
#include "../LVGL/LVGLLock.h"
#include "../Clipboard.h"
#include "BoundedMsgPack.h"
#include "ChatPreview.h"

using namespace RNS;

namespace UI {
namespace LXMF {

ChatScreen::ChatScreen(lv_obj_t* parent)
    : _screen(nullptr), _header(nullptr), _message_list(nullptr), _input_area(nullptr),
      _text_area(nullptr), _btn_send(nullptr), _btn_back(nullptr), _btn_call(nullptr),
      _btn_location(nullptr), _message_store(nullptr), _loading_more(false) {
    LVGL_LOCK();

    // Create screen object
    if (parent) {
        _screen = lv_obj_create(parent);
    } else {
        _screen = lv_obj_create(lv_scr_act());
    }

    lv_obj_set_size(_screen, LV_PCT(100), LV_PCT(100));
    lv_obj_clear_flag(_screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(_screen, Theme::surface(), 0);
    lv_obj_set_style_bg_opa(_screen, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(_screen, 0, 0);
    lv_obj_set_style_border_width(_screen, 0, 0);
    lv_obj_set_style_radius(_screen, 0, 0);

    // Create UI components
    create_header();
    create_message_list();
    create_input_area();

    // Hide by default
    hide();

    TRACE("ChatScreen created");
}

ChatScreen::~ChatScreen() {
    LVGL_LOCK();
    if (_screen) {
        lv_obj_del(_screen);
    }
}

void ChatScreen::create_header() {
    _header = lv_obj_create(_screen);
    lv_obj_set_size(_header, LV_PCT(100), 36);
    lv_obj_align(_header, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(_header, Theme::surfaceHeader(), 0);
    lv_obj_set_style_border_width(_header, 0, 0);
    lv_obj_set_style_radius(_header, 0, 0);
    lv_obj_set_style_pad_all(_header, 0, 0);

    // Back button
    _btn_back = lv_btn_create(_header);
    lv_obj_set_size(_btn_back, 50, 28);
    lv_obj_align(_btn_back, LV_ALIGN_LEFT_MID, 4, 0);
    lv_obj_set_style_bg_color(_btn_back, Theme::btnSecondary(), 0);
    lv_obj_set_style_bg_color(_btn_back, Theme::btnSecondaryPressed(), LV_STATE_PRESSED);
    lv_obj_add_event_cb(_btn_back, on_back_clicked, LV_EVENT_CLICKED, this);

    lv_obj_t* label_back = lv_label_create(_btn_back);
    lv_label_set_text(label_back, LV_SYMBOL_LEFT);
    lv_obj_center(label_back);
    lv_obj_set_style_text_color(label_back, Theme::textSecondary(), 0);

    // Peer name/hash (will be set when conversation is loaded)
    lv_obj_t* label_peer = lv_label_create(_header);
    lv_label_set_text(label_peer, "Chat");
    lv_obj_align(label_peer, LV_ALIGN_LEFT_MID, 60, 0);
    lv_obj_set_style_text_color(label_peer, Theme::textPrimary(), 0);
    lv_obj_set_style_text_font(label_peer, &lv_font_montserrat_16, 0);
    lv_obj_set_width(label_peer, 145);
    lv_label_set_long_mode(label_peer, LV_LABEL_LONG_DOT);

    // Voice call button (right side of header)
    _btn_call = lv_btn_create(_header);
    lv_obj_set_size(_btn_call, 50, 28);
    lv_obj_align(_btn_call, LV_ALIGN_RIGHT_MID, -2, 0);
    lv_obj_set_style_bg_color(_btn_call, Theme::successDark(), 0);
    lv_obj_set_style_bg_color(_btn_call, Theme::successPressed(), LV_STATE_PRESSED);
    lv_obj_add_event_cb(_btn_call, on_call_clicked, LV_EVENT_CLICKED, this);

    lv_obj_t* label_call = lv_label_create(_btn_call);
    lv_label_set_text(label_call, LV_SYMBOL_CALL);
    lv_obj_center(label_call);
    lv_obj_set_style_text_color(label_call, Theme::textPrimary(), 0);

    // Peer-scoped location sharing is reachable only from an active chat.
    _btn_location = lv_btn_create(_header);
    lv_obj_set_size(_btn_location, 44, 28);
    lv_obj_align(_btn_location, LV_ALIGN_RIGHT_MID, -56, 0);
    lv_obj_set_style_bg_color(_btn_location, Theme::btnSecondary(), 0);
    lv_obj_add_event_cb(_btn_location, on_location_clicked, LV_EVENT_CLICKED, this);
    lv_obj_t* label_location = lv_label_create(_btn_location);
    lv_label_set_text(label_location, LV_SYMBOL_GPS);
    lv_obj_center(label_location);
}

void ChatScreen::create_message_list() {
    _message_list = lv_obj_create(_screen);
    lv_obj_set_size(_message_list, LV_PCT(100), 152);  // 240 - 36 (header) - 52 (input)
    lv_obj_align(_message_list, LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_set_style_pad_all(_message_list, 4, 0);
    lv_obj_set_style_pad_gap(_message_list, 4, 0);
    lv_obj_set_style_bg_color(_message_list, lv_color_hex(0x0d0d0d), 0);  // Slightly darker
    lv_obj_set_style_border_width(_message_list, 0, 0);
    lv_obj_set_style_radius(_message_list, 0, 0);
    lv_obj_set_flex_flow(_message_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(_message_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    // Add scroll event for infinite scroll (load more when at top)
    lv_obj_add_event_cb(_message_list, on_scroll, LV_EVENT_SCROLL_END, this);
}

void ChatScreen::create_input_area() {
    _input_area = lv_obj_create(_screen);
    lv_obj_set_size(_input_area, LV_PCT(100), 52);
    lv_obj_align(_input_area, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(_input_area, Theme::surfaceHeader(), 0);
    lv_obj_set_style_border_width(_input_area, 0, 0);
    lv_obj_set_style_radius(_input_area, 0, 0);
    lv_obj_set_style_pad_all(_input_area, 0, 0);
    lv_obj_clear_flag(_input_area, LV_OBJ_FLAG_SCROLLABLE);

    // Text area for message input
    _text_area = lv_textarea_create(_input_area);
    lv_obj_set_size(_text_area, 241, 40);
    lv_obj_align(_text_area, LV_ALIGN_LEFT_MID, 4, 0);
    lv_textarea_set_placeholder_text(_text_area, "Type message...");
    lv_textarea_set_one_line(_text_area, false);
    lv_textarea_set_max_length(_text_area, 500);
    lv_obj_set_style_bg_color(_text_area, Theme::surfaceInput(), 0);
    lv_obj_set_style_text_color(_text_area, Theme::textPrimary(), 0);
    lv_obj_set_style_border_color(_text_area, Theme::border(), 0);

    // Add long-press for paste
    lv_obj_add_event_cb(_text_area, on_textarea_long_pressed, LV_EVENT_LONG_PRESSED, this);

    // Send button
    _btn_send = lv_btn_create(_input_area);
    lv_obj_set_size(_btn_send, 67, 40);
    lv_obj_align(_btn_send, LV_ALIGN_RIGHT_MID, -4, 0);
    lv_obj_set_style_bg_color(_btn_send, Theme::successDark(), 0);
    lv_obj_set_style_bg_color(_btn_send, Theme::successPressed(), LV_STATE_PRESSED);
    lv_obj_add_event_cb(_btn_send, on_send_clicked, LV_EVENT_CLICKED, this);

    lv_obj_t* label_send = lv_label_create(_btn_send);
    lv_label_set_text(label_send, "Send");
    lv_obj_center(label_send);
    lv_obj_set_style_text_color(label_send, Theme::textPrimary(), 0);
}

void ChatScreen::load_conversation(const Bytes& peer_hash, ::LXMF::MessageStore& store) {
    LVGL_LOCK();
    _message_store = &store;
    _initial_read_pending.store(true);

    // Same-peer re-open (back to the list and re-tap): the content is
    // already committed by prepare_conversation() and the rows are still
    // built — usually nothing to do, keeping re-opens free of store I/O.
    // Exception: a message for this peer persisted while the chat was
    // hidden (on_message_received only appends to the visible chat). The
    // live count is one in-memory index read (no LittleFS); on a mismatch
    // fall through to the peer-change path, which resets the list and
    // re-arms prepare_conversation() so the main loop re-gathers off-lock.
    if (_peer_hash == peer_hash && _prepared_peer_hash == peer_hash) {
        const std::vector<Bytes> live_hashes =
            store.get_messages_for_conversation(peer_hash);
        if (live_hashes.size() == _prepared_message_count &&
            live_hashes == _all_message_hashes &&
            _window.isNewestPageRendered()) {
            return;
        }
        INFO("Same-peer re-open: incomplete page or new message(s); re-gathering");
        _prepared_message_count = 0;
    }

    const bool peer_changed = _peer_hash != peer_hash;
    _peer_hash = peer_hash;

    // A failed send retains its text until the main loop accepts or rejects
    // it. Reset both that text and its completion marker when the recipient
    // changes; a same-peer re-open must not erase a draft the user is editing.
    if (peer_changed) {
        _pending_submitted_text.clear();
        lv_textarea_set_text(_text_area, "");
    }

    // A peer change cancels any in-flight background fill from the
    // previous conversation (it would otherwise prepend the previous
    // conversation's older rows into the new one). prepare_conversation()
    // re-arms the fill for the new peer once its metadata is gathered.
    if (_bg_fill_active.exchange(false)) {
        _keep_bottom_during_background_fill.store(false);
        _bg_fill_target = _window.start();  // fill is a no-op now
    }
    _resume_newest_forward_fill.store(false);
    _deferred_newest_read.store(false);
    _bg_fill_reverse.store(false);

    // LVGL-task side of a conversation open: navigation + list reset only.
    // The store reads (identity recall, display name, message index, per-
    // message metadata) moved to prepare_conversation() on the main loop —
    // a cold open does dozens of LittleFS/ustore reads that take seconds on
    // a degraded filesystem, and running them here (under the LVGL lock,
    // held by replace_route) held the mutex past the 5s deadlock guard and
    // rebooted the device (assert at LVGLLock.h:45). Same defect class as
    // the send path; same fix (see OutgoingSendMailbox.h / UIManager::
    // service_pending_sends).
    {
        char log_buf[64];
        snprintf(log_buf, sizeof(log_buf), "Opening conversation with peer %.8s...",
                 peer_hash.toHex().c_str());
        INFO(log_buf);
    }

    // Clear existing messages and row tracking (rows are rebuilt by
    // prepare_conversation()'s commit once the metadata is gathered).
    lv_obj_clean(_message_list);
    _window.clear();
    _all_message_hashes.clear();

    // Header shows the truncated hash immediately; prepare_conversation()
    // upgrades it to the resolved display name once recall completes.
    lv_obj_t* label_peer = lv_obj_get_child(_header, 1);  // Second child is peer label
    {
        char hash_buf[20];
        snprintf(hash_buf, sizeof(hash_buf), "%.12s...", peer_hash.toHex().c_str());
        lv_label_set_text(label_peer, hash_buf);
    }

    // Arm a prepare for this peer. Bumping the generation discards any
    // in-flight prepare for a previous (or same) peer: its commit re-checks
    // the generation before touching the UI. The fill generation is bumped
    // too, so a background-fill batch in flight while the list is reset
    // drops its (now stale) result.
    _prepared_peer_hash = Bytes();
    _prepared_message_count = 0;
    _prepare_generation++;
    _fill_generation++;
}

void ChatScreen::prepare_conversation() {
    // Called from UIManager::update() on the main loop. The guard and the
    // commit are short locked sections; the store I/O between them (identity
    // recall, display name, message index, per-message metadata) runs OFF the
    // LVGL lock, so a slow cold open can't hold the mutex past the 5s
    // deadlock guard.
    Bytes peer_hash;
    uint32_t generation = 0;
    ::LXMF::MessageStore* store = nullptr;
    {
        LVGL_LOCK();
        if (!_message_store || _peer_hash.size() == 0) {
            return;
        }
        if (_prepared_peer_hash == _peer_hash) {
            return;  // already prepared for this peer
        }
        peer_hash = _peer_hash;
        generation = _prepare_generation;
        store = _message_store;
    }

    // ── slow I/O, off the LVGL lock ────────────────────────────────────────
    // Three-tier display name resolution (mirrors ConversationListScreen):
    //   1. Live announce cache (Identity::recall_app_data)
    //   2. MessageStore-persisted name (survives reboots)
    //   3. Truncated hash (already shown by load_conversation)
    // When (1) hits, write through to the persistent cache so future
    // cold boots get the name back without waiting for a re-announce.
    String peer_name;
    Bytes app_data = Identity::recall_app_data(peer_hash);
    if (app_data && app_data.size() > 0) {
        peer_name = parse_display_name(app_data);
        if (peer_name.length() > 0) {
            store->set_display_name(peer_hash, std::string(peer_name.c_str()));
        }
    }
    if (peer_name.length() == 0) {
        std::string cached = store->get_display_name(peer_hash);
        if (!cached.empty()) {
            peer_name = String(cached.c_str());
        }
    }

    // Load all message hashes from store (sorted by timestamp).
    std::vector<Bytes> all_hashes = store->get_messages_for_conversation(peer_hash);

    // Gather only the few NEWEST messages (the rest of the page is streamed
    // in by tick_background_fill() a couple per main-loop tick).
    size_t display_start_idx = 0;
    if (all_hashes.size() > INITIAL_RENDER) {
        display_start_idx = all_hashes.size() - INITIAL_RENDER;
    }

    std::vector<MessageItem> items;
    items.reserve(INITIAL_RENDER);
    for (size_t i = display_start_idx; i < all_hashes.size(); i++) {
        // Fast metadata loader (cache hit: O(1) in-memory; miss: one
        // LittleFS read that warms the cache for every later touch).
        ::LXMF::MessageStore::MessageMetadata meta =
            store->load_message_metadata(all_hashes[i]);
        if (!meta.valid) {
            continue;
        }
        MessageItem item;
        item.message_hash = all_hashes[i];
        item.history_index = i;
        Pyxis::Chat::ChatPreview preview;
        Pyxis::Chat::makeChatPreview(
            reinterpret_cast<const uint8_t*>(meta.content.data()), meta.content.size(), preview);
        item.content = String(preview.data, preview.size);
        format_timestamp(meta.timestamp, item.timestamp_str, sizeof(item.timestamp_str));
        item.outgoing = !meta.incoming;
        item.delivered = (meta.state == static_cast<int>(::LXMF::Type::Message::DELIVERED));
        item.failed = (meta.state == static_cast<int>(::LXMF::Type::Message::FAILED));
        items.push_back(item);
    }

    {
        char log_buf[80];
        snprintf(log_buf, sizeof(log_buf), "  Found %zu messages, displaying %zu",
                 all_hashes.size(), items.size());
        INFO(log_buf);
    }
    // ───────────────────────────────────────────────────────────────────────

    // ── commit, brief LVGL lock ────────────────────────────────────────────
    {
        LVGL_LOCK();
        // The conversation changed (or this peer was re-opened) while the
        // I/O ran; the newer open owns the UI now.
        if (_peer_hash != peer_hash || _prepare_generation != generation) {
            return;
        }
        if (peer_name.length() > 0) {
            lv_obj_t* label_peer = lv_obj_get_child(_header, 1);  // Second child is peer label
            lv_label_set_text(label_peer, peer_name.c_str());
        }
        _all_message_hashes = std::move(all_hashes);
        // A re-prepare replaces the rendered window, but never the complete
        // stored history index. Reset the row containers before rebuilding.
        lv_obj_clean(_message_list);
        _window.reset(_all_message_hashes.size(), items.size());
        for (const auto& item : items) {
            lv_obj_t* row = create_message_bubble(item);
            lv_obj_t* evicted_row = nullptr;
            if (_window.push_back(item, row, &evicted_row) && evicted_row) {
                lv_obj_del(evicted_row);
            }
        }
        _window.set_range(display_start_idx, _all_message_hashes.size(),
                          _all_message_hashes.size());

        // Queue the rest of the first page to stream in on the main loop. Set
        // the target before activating so tick sees a consistent target.
        _bg_fill_target = (_all_message_hashes.size() > MESSAGES_PER_PAGE)
                              ? _all_message_hashes.size() - MESSAGES_PER_PAGE
                              : 0;
        _window.beginNewestPage(_bg_fill_target, _all_message_hashes.size());
        std::vector<size_t> initial_indices;
        std::vector<RNS::Bytes> initial_hashes;
        for (size_t i = display_start_idx; i < _all_message_hashes.size(); ++i) {
            initial_indices.push_back(i);
            initial_hashes.push_back(_all_message_hashes[i]);
        }
        _window.recordRenderedBatch(initial_hashes, initial_indices, items);
        const bool initial_fill_active = _window.start() > _bg_fill_target;
        _bg_fill_reverse.store(false);
        _keep_bottom_during_background_fill.store(initial_fill_active);
        _resume_newest_forward_fill.store(initial_fill_active);
        _deferred_newest_read.store(false);
        _bg_fill_active.store(initial_fill_active);
        // The commit rebuilt the list; any in-flight fill batch is stale.
        _fill_generation++;

        _prepared_peer_hash = peer_hash;
        _prepared_message_count = _all_message_hashes.size();
        _initial_read_pending.store(true);
        scroll_to_bottom();
        queue_initial_read_if_visible();
    }
}

void ChatScreen::refresh() {
    // Request a full re-gather of this conversation's content: the main
    // loop's prepare_conversation() does the store reads off the LVGL lock
    // and commits the result under a brief lock. (The old synchronous
    // implementation re-read the index + every page of metadata here under
    // the lock — the same stall class this fix removes.) Bumping the
    // generation discards any in-flight prepare so the re-gather is fresh.
    LVGL_LOCK();
    if (!_message_store || _peer_hash.size() == 0) {
        return;
    }
    INFO("Refreshing chat messages");
    _prepared_peer_hash = Bytes();
    _prepared_message_count = 0;
    _prepare_generation++;
    _fill_generation++;
    _bg_fill_active.store(false);
    _bg_fill_reverse.store(false);
    _keep_bottom_during_background_fill.store(false);
    _resume_newest_forward_fill.store(false);
    _deferred_newest_read.store(false);
    _initial_read_pending.store(true);
}

void ChatScreen::stop_forward_fill() {
    // Called with LVGL_LOCK held. UIManager's callback rechecks route and peer
    // before queueing the request; the viewport is checked after final layout.
    const bool deferred_read = _deferred_newest_read.exchange(false);
    _bg_fill_active.store(false);
    _keep_bottom_during_background_fill.store(false);
    _resume_newest_forward_fill.store(false);
    if (deferred_read && _window.isNewestPageRendered()) {
        lv_obj_update_layout(_message_list);
        if (lv_obj_get_scroll_bottom(_message_list) <= 5 && _mark_read_callback) {
            _initial_read_pending.store(false);
            _mark_read_callback(
                ReadAcknowledgement{_peer_hash, _window.messages().back().message_hash});
        }
    }
    queue_initial_read_if_visible();
}

// Stream a page in either direction, called from UIManager::update() on the
// main loop. Each batch commits under a brief LVGL lock, so a large conversation
// fills in without freezing the UI or holding the lock during disk I/O.
void ChatScreen::tick_background_fill() {
    if (!_bg_fill_active.load()) {
        return;
    }

    bool reverse = false;
    uint32_t generation = 0;
    size_t window_start = 0;
    size_t window_end = 0;
    size_t fill_target = 0;
    {
        // The LVGL task may append a live row between main-loop ticks. Take
        // only a range snapshot here; never hold the lock during metadata I/O.
        LVGL_LOCK();
        if (!_bg_fill_active.load()) {
            return;
        }
        queue_initial_read_if_visible();
        reverse = _bg_fill_reverse.load();
        generation = _fill_generation;
        window_start = _window.start();
        window_end = _window.end();
        fill_target = _bg_fill_target;
        if ((!reverse && window_start <= fill_target) ||
            (reverse && window_end >= fill_target)) {
            if (!reverse) {
                stop_forward_fill();
            } else {
                _bg_fill_active.store(false);
                _keep_bottom_during_background_fill.store(false);
                _resume_newest_forward_fill.store(false);
                _deferred_newest_read.store(false);
            }
            return;
        }
    }

    if (!reverse) {
        size_t remaining = window_start - fill_target;
        load_more_messages(remaining < BG_FILL_BATCH ? remaining : BG_FILL_BATCH);
        {
            LVGL_LOCK();
            if (_fill_generation != generation ||
                reverse != _bg_fill_reverse.load() ||
                !_bg_fill_active.load()) {
                return;
            }
            window_start = _window.start();
            fill_target = _bg_fill_target;
            if (_keep_bottom_during_background_fill.load()) {
                scroll_to_bottom();
            }
            if (window_start <= fill_target) {
                stop_forward_fill();
            }
        }
        return;
    }

    size_t remaining = fill_target - window_end;
    load_more_messages(remaining < BG_FILL_BATCH ? remaining : BG_FILL_BATCH);
    {
        LVGL_LOCK();
        if (_fill_generation != generation ||
            reverse != _bg_fill_reverse.load() ||
            !_bg_fill_active.load()) {
            return;
        }
        window_end = _window.end();
        // load_more_messages() may re-arm an empty reverse recovery after
        // invalid metadata. Use the current target before deciding to stop.
        fill_target = _bg_fill_target;
        if (_keep_bottom_during_background_fill.load()) {
            scroll_to_bottom();
        }
        if (window_end >= fill_target) {
            _bg_fill_active.store(false);
            _keep_bottom_during_background_fill.store(false);
            _resume_newest_forward_fill.store(false);
            _deferred_newest_read.store(false);
        }
    }
}

// Stream a page in a few at a time, called from UIManager::update() on the
// main loop. Each batch's metadata reads run OFF the LVGL lock (a cold
// batch is 2+ LittleFS reads, which on a degraded filesystem can approach the
// 5s guard), and only the row insertion takes a brief lock.
void ChatScreen::load_more_messages(size_t batch) {
    std::vector<Bytes> hashes;
    std::vector<size_t> hash_indices;
    RNS::Bytes peer_hash;
    ::LXMF::MessageStore* store = nullptr;
    uint32_t generation = 0;
    size_t new_start_idx = 0;
    size_t new_end_idx = 0;
    bool reverse = false;
    {
        LVGL_LOCK();
        if (_loading_more || !_message_store) {
            return;  // Already loading
        }

        reverse = _bg_fill_reverse.load();
        if (!reverse && _window.start() == 0) {
            return;  // Already at the beginning
        }
        if (reverse && _window.end() >= _all_message_hashes.size()) {
            return;  // Already at the newest end
        }

        _loading_more = true;
        generation = _fill_generation;
        peer_hash = _peer_hash;
        store = _message_store;

        size_t load_count = batch;
        if (reverse) {
            const size_t available = _all_message_hashes.size() - _window.end();
            if (available < load_count) {
                load_count = available;
            }
            new_end_idx = _window.end() + load_count;
            // Newer pages are read oldest-to-newest so append preserves order.
            for (size_t i = _window.end(); i < new_end_idx; ++i) {
                hashes.push_back(_all_message_hashes[i]);
                hash_indices.push_back(i);
            }
        } else {
            if (_window.start() < load_count) {
                load_count = _window.start();
            }
            new_start_idx = _window.start() - load_count;
            // Older pages are read newest-first; each prepend reverses them
            // into the same oldest-to-newest order as the existing window.
            for (size_t n = 0; n < load_count; ++n) {
                const size_t index = _window.start() - 1 - n;
                hashes.push_back(_all_message_hashes[index]);
                hash_indices.push_back(index);
            }
        }

        INFO("Loading more messages...");
    }

    // ── metadata I/O, off the LVGL lock ─────────────────────────────────
    std::vector<MessageItem> items;
    items.reserve(hashes.size());
    for (size_t n = 0; n < hashes.size(); ++n) {
        const auto& msg_hash = hashes[n];
        ::LXMF::MessageStore::MessageMetadata meta = store->load_message_metadata(msg_hash);
        if (!meta.valid) {
            continue;
        }
        MessageItem item;
        item.message_hash = msg_hash;
        item.history_index = hash_indices[n];
        Pyxis::Chat::ChatPreview preview;
        Pyxis::Chat::makeChatPreview(
            reinterpret_cast<const uint8_t*>(meta.content.data()), meta.content.size(), preview);
        item.content = String(preview.data, preview.size);
        format_timestamp(meta.timestamp, item.timestamp_str, sizeof(item.timestamp_str));
        item.outgoing = !meta.incoming;
        item.delivered = (meta.state == static_cast<int>(::LXMF::Type::Message::DELIVERED));
        item.failed = (meta.state == static_cast<int>(::LXMF::Type::Message::FAILED));
        items.push_back(item);
    }
    // ─────────────────────────────────────────────────────────────────────

    // ── commit, brief LVGL lock ─────────────────────────────────────────
    LVGL_LOCK();
    if (_peer_hash != peer_hash || _fill_generation != generation ||
        reverse != _bg_fill_reverse.load()) {
        // Conversation changed, a live arrival invalidated the fill, or the
        // direction changed while metadata reads were in flight.
        _loading_more = false;
        return;
    }

    // lv_obj_get_content_height() is the viewport's inner height, not the
    // scrollable content extent. Anchor a surviving row instead: its content
    // y-coordinate changes by exactly the insertion/eviction displacement.
    lv_obj_update_layout(_message_list);
    const lv_coord_t old_scroll_y = lv_obj_get_scroll_y(_message_list);
    lv_obj_t* anchor_row = nullptr;
    RNS::Bytes anchor_hash;
    lv_coord_t anchor_y = 0;
    if (!_window.messages().empty()) {
        anchor_hash = reverse ? _window.messages().back().message_hash
                              : _window.messages().front().message_hash;
        _window.find_row(anchor_hash, anchor_row);
        if (anchor_row) {
            anchor_y = lv_obj_get_y(anchor_row);
        }
    }

    if (reverse) {
        for (const auto& item : items) {
            lv_obj_t* row = create_message_bubble(item);
            lv_obj_t* evicted_row = nullptr;
            if (_window.push_back(item, row, &evicted_row) && evicted_row) {
                lv_obj_del(evicted_row);
            }
        }
        // Register the batch even when recovery begins without a prior
        // on_scroll scheduling call. beginNewestPage preserves earlier
        // requested indices and never moves the tracked end backwards.
        _window.beginNewestPage(_window.end(), new_end_idx);
        _window.recordRenderedBatch(hashes, hash_indices, items);
        _window.set_range(_window.start(), new_end_idx, _all_message_hashes.size());
        // Reaching the newest hash does not imply that the rows are visible.
        // Read acknowledgement is handled by the user-driven scroll path.
        if (items.empty() && _window.messages().empty()) {
            size_t recovery_end = 0;
            if (_window.replacement_page(MESSAGES_PER_PAGE, &recovery_end)) {
                // Invalid metadata can advance an empty reverse window without
                // rendering rows. Keep recovery alive through retained hashes
                // instead of waiting for a scroll event from an empty list.
                _bg_fill_target = recovery_end;
                _window.beginNewestPage(_window.end(), recovery_end);
                _resume_newest_forward_fill.store(false);
                _deferred_newest_read.store(false);
                _bg_fill_active.store(true);
            }
        }
    } else {
        // Live arrivals may fill the bounded window while this older batch is
        // in flight. Do not prepend by evicting either end: that would leave a
        // gap in the range used by later paging. Stop the obsolete cold-open
        // fill and rebase read tracking to the contiguous rows now owned.
        if (_resume_newest_forward_fill.load() && !items.empty() &&
            items.size() > _window.capacity() - _window.size()) {
            _loading_more = false;
            if (_window.at_newest() &&
                _window.size() == _window.end() - _window.start()) {
                _window.rebaseNewestPage(_window.start(), _window.end());
            }
            stop_forward_fill();
            return;
        }
        for (const auto& item : items) {
            lv_obj_t* row = create_message_bubble(item);
            lv_obj_move_to_index(row, 0);
            lv_obj_t* evicted_row = nullptr;
            if (_window.push_front(item, row, &evicted_row) && evicted_row) {
                lv_obj_del(evicted_row);
            }
        }
        _window.recordRenderedBatch(hashes, hash_indices, items);
        _window.set_range(new_start_idx, _window.end(), _all_message_hashes.size());
    }

    _loading_more = false;
    lv_obj_update_layout(_message_list);
    if (!_keep_bottom_during_background_fill.load()) {
        lv_obj_t* current_anchor = nullptr;
        if (anchor_row && _window.find_row(anchor_hash, current_anchor) &&
            current_anchor == anchor_row) {
            lv_coord_t restored = old_scroll_y + (lv_obj_get_y(anchor_row) - anchor_y);
            if (restored < 0) {
                restored = 0;
            }
            lv_obj_scroll_to_y(_message_list, restored, LV_ANIM_OFF);
        } else if (anchor_row) {
            lv_obj_scroll_to_y(_message_list, old_scroll_y, LV_ANIM_OFF);
        }
    }
    {
        char log_buf[48];
        snprintf(log_buf, sizeof(log_buf), "  Now displaying %zu messages", _window.size());
        INFO(log_buf);
    }
    queue_initial_read_if_visible();
}

void ChatScreen::scroll_to_bottom() {
    LVGL_LOCK();
    // Flex children are laid out lazily. Resolve their final heights before
    // asking LVGL for the maximum offset, otherwise a just-opened chat can
    // scroll against the old zero-height layout and remain at the top.
    lv_obj_update_layout(_message_list);
    lv_obj_scroll_to_y(_message_list, LV_COORD_MAX, LV_ANIM_OFF);
}

void ChatScreen::on_scroll(lv_event_t* event) {
    ChatScreen* screen = (ChatScreen*)lv_event_get_user_data(event);
    screen->queue_initial_read_if_visible();
    if (screen->_bg_fill_active.load()) {
        return;
    }

    // LVGL passes the input device for user scroll-end events, but NULL for
    // programmatic bottom-scroll and anchor-restoration events. Only the user
    // event may acknowledge messages after the user reaches the newest row.
    const bool user_driven = lv_event_get_param(event) != nullptr;
    const bool at_top = lv_obj_get_scroll_top(screen->_message_list) <= 5;
    const bool at_bottom = lv_obj_get_scroll_bottom(screen->_message_list) <= 5;
    const auto decision = Pyxis::Chat::makeChatScrollDecision(
        user_driven, at_top, at_bottom,
        screen->_window.start() > 0,
        screen->_window.end() < screen->_all_message_hashes.size(),
        screen->_window.isNewestPageRendered());

    // Read acknowledgement is independent of older paging: when both edges
    // are true, acknowledge a complete visible newest page and still page.
    if (decision.acknowledge_read &&
        !screen->_window.messages().empty() &&
        screen->_window.messages().back().history_index + 1 ==
            screen->_all_message_hashes.size() &&
        screen->_mark_read_callback) {
        screen->_mark_read_callback(
            ReadAcknowledgement{screen->_peer_hash,
                                screen->_window.messages().back().message_hash});
    }

    if (decision.load_older) {
        // Near the top: stream older messages incrementally on the main loop.
        // Target and direction are visible before active is observed.
        screen->_keep_bottom_during_background_fill.store(false);
        screen->_resume_newest_forward_fill.store(false);
        screen->_deferred_newest_read.store(false);
        screen->_bg_fill_reverse.store(false);
        screen->_bg_fill_target = (screen->_window.start() > MESSAGES_PER_PAGE)
                                      ? screen->_window.start() - MESSAGES_PER_PAGE
                                      : 0;
        screen->_bg_fill_active.store(true);
    } else if (decision.load_newer) {
        // A bounded older window may have evicted its newest rows. Paging at
        // the bottom walks back toward the live end without reloading storage.
        // Keep the current row anchored; only cold-open background fill pins.
        screen->_keep_bottom_during_background_fill.store(false);
        screen->_resume_newest_forward_fill.store(false);
        screen->_deferred_newest_read.store(false);
        screen->_bg_fill_reverse.store(true);
        const size_t page_start = screen->_window.end();
        const size_t remaining = screen->_all_message_hashes.size() - page_start;
        screen->_bg_fill_target = remaining > MESSAGES_PER_PAGE
                                      ? page_start + MESSAGES_PER_PAGE
                                      : screen->_all_message_hashes.size();
        screen->_window.beginNewestPage(page_start, screen->_bg_fill_target);
        screen->_bg_fill_active.store(true);
    }
}

lv_obj_t* ChatScreen::create_message_bubble(const MessageItem& item) {
    // Create a full-width row container for alignment
    lv_obj_t* row = lv_obj_create(_message_list);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    // Create the actual message bubble inside the row
    lv_obj_t* bubble = lv_obj_create(row);
    lv_obj_set_width(bubble, LV_PCT(80));
    lv_obj_set_height(bubble, LV_SIZE_CONTENT);

    // Style based on incoming/outgoing
    if (item.outgoing) {
        // Outgoing: purple, align right
        lv_obj_set_style_bg_color(bubble, Theme::primary(), 0);
        lv_obj_align(bubble, LV_ALIGN_RIGHT_MID, 0, 0);
    } else {
        // Incoming: gray, align left
        lv_obj_set_style_bg_color(bubble, lv_color_hex(0x424242), 0);
        lv_obj_align(bubble, LV_ALIGN_LEFT_MID, 0, 0);
    }

    lv_obj_set_style_radius(bubble, 10, 0);
    lv_obj_set_style_pad_all(bubble, 8, 0);
    lv_obj_clear_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);

    // Enable clickable for long-press detection
    lv_obj_add_flag(bubble, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(bubble, on_message_long_pressed, LV_EVENT_LONG_PRESSED, this);

    // Build status text using char buffer to avoid String fragmentation
    char status_text[32];
    build_status_text(status_text, sizeof(status_text), item.timestamp_str,
                      item.outgoing, item.delivered, item.failed);

    // item.content is already a bounded UTF-8 preview. The full text stays in
    // MessageStore and is reloaded by tick_pending_full_message() on long-press.

    // Calculate text widths to decide layout
    // Bubble is 80% of 320 = 256px, minus 16px padding = 240px usable
    const lv_coord_t bubble_inner_width = 240;
    const lv_font_t* font = &lv_font_montserrat_14;
    const lv_coord_t gap = 12;  // Space between message and timestamp

    lv_coord_t msg_width = lv_txt_get_width(
        item.content.c_str(), item.content.length(), font, 0, LV_TEXT_FLAG_NONE);
    lv_coord_t status_width = lv_txt_get_width(
        status_text, strlen(status_text), font, 0, LV_TEXT_FLAG_NONE);

    // Use single-line layout if message + timestamp fit on one row
    bool single_line = (msg_width + status_width + gap) <= bubble_inner_width;

    if (single_line) {
        // Row layout: message and timestamp side by side
        lv_obj_set_flex_flow(bubble, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(bubble, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        // Message content
        lv_obj_t* label_content = lv_label_create(bubble);
        lv_label_set_text(label_content, item.content.c_str());
        lv_obj_set_style_text_color(label_content, lv_color_white(), 0);

        // Timestamp on same row
        lv_obj_t* label_status = lv_label_create(bubble);
        lv_label_set_text(label_status, status_text);
        lv_obj_set_style_text_color(label_status, Theme::textTertiary(), 0);
        lv_obj_set_style_text_font(label_status, font, 0);
    } else {
        // Column layout: message above, timestamp below (for longer messages)
        lv_obj_set_flex_flow(bubble, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(bubble, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

        // Message content with wrapping
        lv_obj_t* label_content = lv_label_create(bubble);
        lv_label_set_text(label_content, item.content.c_str());
        lv_label_set_long_mode(label_content, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(label_content, LV_PCT(100));
        lv_obj_set_style_text_color(label_content, lv_color_white(), 0);

        // Timestamp on its own row
        lv_obj_t* label_status = lv_label_create(bubble);
        lv_label_set_text(label_status, status_text);
        lv_obj_set_width(label_status, LV_PCT(100));
        lv_obj_set_style_text_align(label_status, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_color(label_status, Theme::textTertiary(), 0);
        lv_obj_set_style_text_font(label_status, font, 0);
    }
    return row;
}

bool ChatScreen::add_message(const ::LXMF::LXMessage& message, bool outgoing) {
    LVGL_LOCK();
    MessageItem item;
    item.message_hash = message.hash();
    // save_message() reports success for an existing hash without changing the
    // store's conversation index. Keep the UI index and row map in lockstep.
    if (std::find(_all_message_hashes.begin(), _all_message_hashes.end(),
                  item.message_hash) != _all_message_hashes.end()) {
        return false;
    }

    _deferred_newest_read.store(false);
    Pyxis::Chat::ChatPreview preview;
    Pyxis::Chat::makeChatPreview(message.content().data(), message.content().size(), preview);
    item.content = String(preview.data, preview.size);
    format_timestamp(message.timestamp(), item.timestamp_str, sizeof(item.timestamp_str));
    item.outgoing = outgoing;
    item.delivered = false;
    item.failed = false;

    lv_obj_update_layout(_message_list);
    const lv_coord_t old_scroll_y = lv_obj_get_scroll_y(_message_list);
    const bool was_at_bottom = lv_obj_get_scroll_bottom(_message_list) <= 5;
    lv_obj_t* anchor_row = nullptr;
    RNS::Bytes anchor_hash;
    lv_coord_t anchor_y = 0;
    if (!_window.messages().empty()) {
        anchor_hash = _window.messages().back().message_hash;
        _window.find_row(anchor_hash, anchor_row);
        if (anchor_row) {
            anchor_y = lv_obj_get_y(anchor_row);
        }
    }

    // A live arrival makes any in-flight page stale: its captured hash range
    // and generation predate the new history entry. Let the stale commit clear
    // _loading_more rather than allowing a concurrent store read. Keep an
    // empty reverse fill armed so sustained arrivals cannot cancel recovery;
    // its generation still invalidates the stale commit and the next update
    // retries against the current retained index.
    // A cold-open forward fill also stays armed: the generation bump invalidates
    // only the captured batch, and the next tick retries the cancelled range.
    bool keep_empty_recovery = false;
    bool resume_forward_fill = false;
    if (_bg_fill_active.load() || _loading_more) {
        keep_empty_recovery =
            _window.messages().empty() && _bg_fill_active.load() &&
            _bg_fill_reverse.load() && !_window.at_newest();
        resume_forward_fill =
            _resume_newest_forward_fill.load() &&
            !_bg_fill_reverse.load() &&
            _window.newestPageTracking() && _window.at_newest();
        _fill_generation++;
        if (!keep_empty_recovery && !resume_forward_fill) {
            _bg_fill_active.store(false);
        }
        if (!resume_forward_fill) {
            _resume_newest_forward_fill.store(false);
        }
        // Background bottom-pinning is not proof that this row is visible.
        _keep_bottom_during_background_fill.store(false);
    }
    // Likewise, do not let an in-flight prepare overwrite the new history.
    if (_prepared_peer_hash != _peer_hash) {
        _prepare_generation++;
    }

    _all_message_hashes.push_back(item.message_hash);
    // save_message() has already applied microLXMF's hard-cap eviction before
    // this UI commit. Mirror that exact retention in the complete UI index;
    // ChatWindow also removes any rendered rows for hashes evicted by storage.
    size_t evicted_history = 0;
    std::vector<lv_obj_t*> history_evicted_rows;
    const bool was_newest = _window.history_appended(
        ::LXMF::MAX_MESSAGES_PER_CONVERSATION, &evicted_history,
        &history_evicted_rows);
    if (evicted_history > 0) {
        _all_message_hashes.erase(
            _all_message_hashes.begin(),
            _all_message_hashes.begin() + evicted_history);
    }
    item.history_index = _all_message_hashes.size() - 1;
    if (resume_forward_fill && evicted_history > 0 &&
        _window.newestPageTracking()) {
        _bg_fill_target = evicted_history < _bg_fill_target
                              ? _bg_fill_target - evicted_history
                              : 0;
    }
    if (was_newest) {
        // Extend an active request, or arm a fresh last page if retention
        // disarmed it. The new row is rendered below even when it is off-screen;
        // read state is rechecked after any deferred fill completion.
        const size_t page_start = _all_message_hashes.size() > MESSAGES_PER_PAGE
                                      ? _all_message_hashes.size() - MESSAGES_PER_PAGE
                                      : 0;
        if (resume_forward_fill && !_window.newestPageTracking()) {
            // Retention disarmed the old request; complete the fresh last page.
            _bg_fill_target = page_start;
        }
        _window.beginNewestPage(page_start, _all_message_hashes.size());
        if (resume_forward_fill) {
            _bg_fill_active.store(_window.start() > _bg_fill_target);
            if (!_bg_fill_active.load()) {
                _resume_newest_forward_fill.store(false);
            }
        }
    }
    size_t recovery_end = 0;
    if (!was_newest && (evicted_history > 0 || keep_empty_recovery) &&
        _window.replacement_page(MESSAGES_PER_PAGE, &recovery_end)) {
        // Retention can remove every row while the user is viewing older
        // history. Arm the existing main-loop pager directly: an empty list
        // cannot be relied on to emit the scroll event that would do this.
        // Do not pin the viewport or synthesize a scroll event here.
        _keep_bottom_during_background_fill.store(false);
        _resume_newest_forward_fill.store(false);
        _deferred_newest_read.store(false);
        _bg_fill_reverse.store(true);
        _bg_fill_target = recovery_end;
        _window.beginNewestPage(_window.end(), recovery_end);
        _bg_fill_active.store(true);
    }
    for (lv_obj_t* evicted_row : history_evicted_rows) {
        lv_obj_del(evicted_row);
    }
    if (!was_newest && evicted_history == 0) {
        // Keep the older viewport stable. The live hash remains in the complete
        // index and is reachable by paging toward the newest end.
        return false;
    }

        // The range can be at the newest end while the user is still viewing an
        // older viewport. Only a bottom-visible arrival is immediately read.
        // Background bottom-pinning alone is not proof of visibility.
        const bool visible_newest = was_newest && was_at_bottom;
    if (was_newest) {
        lv_obj_t* row = create_message_bubble(item);
        lv_obj_t* evicted_row = nullptr;
        if (_window.push_back(item, row, &evicted_row) && evicted_row) {
            lv_obj_del(evicted_row);
        }
    }

    lv_obj_update_layout(_message_list);
    if (visible_newest) {
        scroll_to_bottom();
    } else {
        lv_obj_t* current_anchor = nullptr;
        if (anchor_row && _window.find_row(anchor_hash, current_anchor) &&
            current_anchor == anchor_row) {
            lv_coord_t restored = old_scroll_y + (lv_obj_get_y(anchor_row) - anchor_y);
            if (restored < 0) {
                restored = 0;
            }
            lv_obj_scroll_to_y(_message_list, restored, LV_ANIM_OFF);
        } else if (anchor_row) {
            lv_obj_scroll_to_y(_message_list, old_scroll_y, LV_ANIM_OFF);
        }
    }
    const bool cold_open_retry =
        _bg_fill_active.load() && !_bg_fill_reverse.load() &&
        _resume_newest_forward_fill.load();
    _deferred_newest_read.store(
        visible_newest && !_window.isNewestPageRendered() && cold_open_retry);
    return visible_newest;
}

void ChatScreen::update_message_status(const Bytes& message_hash, bool delivered) {
    LVGL_LOCK();
    for (auto& msg : _window.messages()) {
        if (msg.message_hash == message_hash) {
            msg.delivered = delivered;
            msg.failed = !delivered;

            // Update just the status label instead of full refresh. Rows that
            // have been evicted simply have no rendered status to update.
            lv_obj_t* row = nullptr;
            if (_window.find_row(message_hash, row)) {
                lv_obj_t* bubble = lv_obj_get_child(row, 0);
                if (bubble) {
                    uint32_t child_count = lv_obj_get_child_cnt(bubble);
                    if (child_count > 0) {
                        lv_obj_t* status_label = lv_obj_get_child(bubble, child_count - 1);
                        if (status_label) {
                            char status_text[32];
                            build_status_text(status_text, sizeof(status_text), msg.timestamp_str,
                                              msg.outgoing, msg.delivered, msg.failed);
                            lv_label_set_text(status_label, status_text);
                        }
                    }
                }
            }
            break;
        }
    }
}

void ChatScreen::set_back_callback(BackCallback callback) {
    _back_callback = callback;
}

void ChatScreen::set_send_message_callback(SendMessageCallback callback) {
    _send_message_callback = callback;
}

void ChatScreen::set_call_callback(CallCallback callback) {
    _call_callback = callback;
}

void ChatScreen::set_location_callback(LocationCallback callback) {
    _location_callback = callback;
}

void ChatScreen::set_mark_read_callback(MarkReadCallback callback) {
    _mark_read_callback = callback;
}

void ChatScreen::queue_initial_read_if_visible() {
    // Called with LVGL_LOCK held. The pending flag is consumed only after the
    // complete newest page and the actual bottom viewport both confirm that
    // the user can see the boundary. Invalid metadata leaves it pending.
    if (!_initial_read_pending.load() || !_mark_read_callback ||
        _window.messages().empty() || !_window.isNewestPageRendered()) {
        return;
    }
    lv_obj_update_layout(_message_list);
    if (lv_obj_get_scroll_bottom(_message_list) > 5) {
        return;
    }
    if (_initial_read_pending.exchange(false)) {
        _mark_read_callback(
            ReadAcknowledgement{_peer_hash, _window.messages().back().message_hash});
    }
}

void ChatScreen::show() {
    LVGL_LOCK();
    lv_obj_clear_flag(_screen, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(_screen);  // Bring to front for touch events
    // refresh() runs while this screen is hidden, so resolve the now-visible
    // flex layout once more before selecting the newest message offset.
    scroll_to_bottom();
    queue_initial_read_if_visible();

    // Add buttons to default group for trackball navigation
    // Note: text area not included since edit mode consumes arrow keys
    lv_group_t* group = LVGL::LVGLInit::get_default_group();
    if (group) {
        if (_btn_back) lv_group_add_obj(group, _btn_back);
        if (_btn_location) lv_group_add_obj(group, _btn_location);
        if (_btn_call) lv_group_add_obj(group, _btn_call);
        if (_btn_send) lv_group_add_obj(group, _btn_send);

        // Focus on back button
        if (_btn_back) {
            lv_group_focus_obj(_btn_back);
        }
    }
}

void ChatScreen::hide() {
    LVGL_LOCK();
    _initial_read_pending.store(false);
    // Remove from focus group when hiding
    lv_group_t* group = LVGL::LVGLInit::get_default_group();
    if (group) {
        if (_btn_back) lv_group_remove_obj(_btn_back);
        if (_btn_location) lv_group_remove_obj(_btn_location);
        if (_btn_call) lv_group_remove_obj(_btn_call);
        if (_btn_send) lv_group_remove_obj(_btn_send);
    }

    lv_obj_add_flag(_screen, LV_OBJ_FLAG_HIDDEN);
}

lv_obj_t* ChatScreen::get_object() {
    return _screen;
}

void ChatScreen::on_back_clicked(lv_event_t* event) {
    ChatScreen* screen = (ChatScreen*)lv_event_get_user_data(event);

    if (screen->_back_callback) {
        screen->_back_callback();
    }
}

void ChatScreen::on_call_clicked(lv_event_t* event) {
    ChatScreen* screen = (ChatScreen*)lv_event_get_user_data(event);

    if (screen->_call_callback) {
        screen->_call_callback();
    }
}

void ChatScreen::on_location_clicked(lv_event_t* event) {
    ChatScreen* screen = (ChatScreen*)lv_event_get_user_data(event);
    if (screen->_location_callback) {
        screen->_location_callback();
    }
}

void ChatScreen::on_send_clicked(lv_event_t* event) {
    ChatScreen* screen = (ChatScreen*)lv_event_get_user_data(event);

    // Get message text
    const char* text = lv_textarea_get_text(screen->_text_area);
    String message(text);

    if (message.length() > 0 && screen->_send_message_callback) {
        // Publish to the main loop. On acceptance the callback records the
        // exact composer state that was submitted (inside the callback, so
        // the marker is set under this same LVGL lock section, BEFORE the
        // main loop can observe the mailbox entry). The composer is cleared
        // only after persistence and queue admission succeed AND only when
        // it still holds that same text. A rejected send keeps the text for
        // a normal re-send, and anything typed after submission is never
        // wiped by the later completion commit.
        screen->_send_message_callback(message);
    }
}

void ChatScreen::set_pending_submitted_text(const std::string& text) {
    // Recursive lock: the send callback runs on the LVGL task under the
    // LVGL lock (on_send_message_from_chat holds it via the click handler's
    // event context); this keeps the marker consistent with the composer.
    LVGL_LOCK();
    _pending_submitted_text = text;
}

void ChatScreen::clear_composer() {
    // Recursive lock: apply_outbound_result() calls this while already
    // holding the LVGL lock.
    LVGL_LOCK();
    // Only clear when a submission is pending (non-empty marker) and the
    // composer still holds exactly the submitted text. Persistence + router
    // admission run on the main loop off the LVGL lock, so the user may
    // have started typing the next message before the commit lands; wiping
    // an edited composer here would erase fresh input. An empty marker
    // (rejected/retained send, or no submission) clears nothing — the
    // retained text is kept deliberately for a normal re-send.
    if (_pending_submitted_text.empty()) {
        return;
    }
    const char* current = lv_textarea_get_text(_text_area);
    if (current == nullptr || _pending_submitted_text != current) {
        return;
    }
    _pending_submitted_text.clear();
    lv_textarea_set_text(_text_area, "");
    lv_group_focus_obj(_text_area);
}

void ChatScreen::format_timestamp(double timestamp, char* buf, size_t buf_size) {
    // Convert to time_t for formatting
    time_t time = (time_t)timestamp;
    struct tm* timeinfo = localtime(&time);

    strftime(buf, buf_size, "%I:%M %p", timeinfo);
}

const char* ChatScreen::get_delivery_indicator(bool outgoing, bool delivered, bool failed) {
    if (!outgoing) {
        return "";  // No indicator for incoming messages
    }

    if (failed) {
        return LV_SYMBOL_CLOSE;  // X for failed
    } else if (delivered) {
        return LV_SYMBOL_OK LV_SYMBOL_OK;  // Double check for delivered
    } else {
        return LV_SYMBOL_OK;  // Single check for sent
    }
}

void ChatScreen::build_status_text(char* buf, size_t buf_size, const char* timestamp,
                                   bool outgoing, bool delivered, bool failed) {
    const char* indicator = get_delivery_indicator(outgoing, delivered, failed);
    if (indicator[0] != '\0') {
        snprintf(buf, buf_size, "%s %s", timestamp, indicator);
    } else {
        snprintf(buf, buf_size, "%s", timestamp);
    }
}

String ChatScreen::parse_display_name(const Bytes& app_data) {
    const auto name = PyxisWire::displayName(app_data.data(), app_data.size());
    return String(name.data, name.size);
}

void ChatScreen::on_message_long_pressed(lv_event_t* event) {
    ChatScreen* screen = (ChatScreen*)lv_event_get_user_data(event);
    lv_obj_t* bubble = lv_event_get_target(event);
    lv_obj_t* row = lv_obj_get_parent(bubble);

    // Bubbles render a display-capped copy (metadata cache / MAX_DISPLAY_
    // CHARS), so the full text must be recovered from the store. This
    // handler runs on the LVGL task and the store is main-loop-only, so
    // record the request and let tick_pending_full_message() (main loop)
    // do the disk read + modal build.
    RNS::Bytes hash;
    for (const auto& kv : screen->_window.rows()) {
        if (kv.second == row) {
            hash = kv.first;
            break;
        }
    }
    if (hash.size() == 0) {
        return;
    }
    if (screen->_pending_full_message.load()) {
        // A request is already queued; the next modal supersedes this one.
        return;
    }
    // Runs while the LVGL task holds the mutex (lvgl_task wraps
    // lv_task_handler in it), so these writes serialize with the main
    // loop's copy of _pending_full_message_hash under LVGL_LOCK.
    screen->_pending_full_message_hash = hash;
    screen->_pending_copy_text = "";
    screen->_pending_full_message.store(true);
}

// Complete a pending long-press full-message request (see
// on_message_long_pressed). Runs on the main loop: the disk-bound
// load_message_content() happens OUTSIDE the LVGL lock (same task that
// does all other store I/O), then the modal is built under LVGL_LOCK().
// This path is user-triggered (once per long press), not per frame.
void ChatScreen::tick_pending_full_message() {
    if (!_pending_full_message.load()) {
        return;
    }
    // Copy the hash under the LVGL lock: the LVGL task writes it while
    // holding that same lock (see on_message_long_pressed), so this is a
    // safe handoff. Then the disk read happens OUTSIDE the lock.
    RNS::Bytes hash;
    {
        LVGL_LOCK();
        if (!_pending_full_message.load()) {
            return;
        }
        hash = _pending_full_message_hash;
        // Clear before the read: a superseding long-press can re-arm while
        // we are here and must not be lost.
        _pending_full_message.store(false);
    }
    if (!_message_store) {
        return;
    }
    String full = String(_message_store->load_message_content(hash).c_str());
    if (full.length() == 0) {
        return;
    }
    LVGL_LOCK();
    _pending_copy_text = full;
    show_full_message(full);
}

// Full-screen scrollable view of a single message's complete text, with Copy.
// Opened by long-pressing a (possibly truncated) bubble.
void ChatScreen::show_full_message(const String& content) {
    lv_obj_t* modal = lv_obj_create(lv_scr_act());
    lv_obj_set_size(modal, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(modal, Theme::surface(), 0);
    lv_obj_set_style_bg_opa(modal, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(modal, 8, 0);
    lv_obj_set_style_radius(modal, 0, 0);
    lv_obj_set_style_border_width(modal, 0, 0);
    lv_obj_set_flex_flow(modal, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(modal, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    // Scrollable content area filling the space above the buttons
    lv_obj_t* scroll = lv_obj_create(modal);
    lv_obj_set_width(scroll, LV_PCT(100));
    lv_obj_set_flex_grow(scroll, 1);
    lv_obj_set_style_bg_opa(scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(scroll, 0, 0);
    lv_obj_set_style_pad_all(scroll, 4, 0);

    lv_obj_t* label = lv_label_create(scroll);
    lv_label_set_text(label, content.c_str());
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(label, LV_PCT(100));
    lv_obj_set_style_text_color(label, Theme::textPrimary(), 0);

    // Button row: Copy + Close
    lv_obj_t* btns = lv_obj_create(modal);
    lv_obj_set_size(btns, LV_PCT(100), 40);
    lv_obj_set_style_bg_opa(btns, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btns, 0, 0);
    lv_obj_set_style_pad_all(btns, 0, 0);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t* copy_btn = lv_btn_create(btns);
    lv_obj_set_style_bg_color(copy_btn, Theme::btnSecondary(), 0);
    lv_obj_add_event_cb(copy_btn, on_full_message_copy, LV_EVENT_CLICKED, this);
    lv_obj_t* copy_lbl = lv_label_create(copy_btn);
    lv_label_set_text(copy_lbl, "Copy");
    lv_obj_center(copy_lbl);

    lv_obj_t* close_btn = lv_btn_create(btns);
    lv_obj_set_style_bg_color(close_btn, Theme::primary(), 0);
    lv_obj_add_event_cb(close_btn, on_full_message_close, LV_EVENT_CLICKED, modal);
    lv_obj_t* close_lbl = lv_label_create(close_btn);
    lv_label_set_text(close_lbl, "Close");
    lv_obj_center(close_lbl);
}

void ChatScreen::on_full_message_copy(lv_event_t* event) {
    ChatScreen* screen = (ChatScreen*)lv_event_get_user_data(event);
    Clipboard::copy(screen->_pending_copy_text);
}

void ChatScreen::on_full_message_close(lv_event_t* event) {
    lv_obj_t* modal = (lv_obj_t*)lv_event_get_user_data(event);
    if (modal) {
        // Async: the close button is a descendant of `modal`, so deleting it
        // synchronously here would free the button whose callback is still
        // running (use-after-free as LVGL keeps dispatching the event).
        lv_obj_del_async(modal);
    }
}

void ChatScreen::on_copy_dialog_action(lv_event_t* event) {
    lv_obj_t* mbox = lv_event_get_current_target(event);
    ChatScreen* screen = (ChatScreen*)lv_event_get_user_data(event);

    uint16_t btn_id = lv_msgbox_get_active_btn(mbox);

    if (btn_id == 0) {  // Copy button
        Clipboard::copy(screen->_pending_copy_text);
    }

    screen->_pending_copy_text = "";
    lv_msgbox_close(mbox);
}

void ChatScreen::on_textarea_long_pressed(lv_event_t* event) {
    ChatScreen* screen = (ChatScreen*)lv_event_get_user_data(event);

    // Only show paste if clipboard has content
    if (!Clipboard::has_content()) {
        return;
    }

    // Show paste dialog
    static const char* btns[] = {"Paste", "Cancel", ""};
    lv_obj_t* mbox = lv_msgbox_create(NULL, "Paste",
        "Paste from clipboard?", btns, false);
    lv_obj_center(mbox);
    lv_obj_add_event_cb(mbox, on_paste_dialog_action, LV_EVENT_VALUE_CHANGED, screen);
}

void ChatScreen::on_paste_dialog_action(lv_event_t* event) {
    lv_obj_t* mbox = lv_event_get_current_target(event);
    ChatScreen* screen = (ChatScreen*)lv_event_get_user_data(event);

    uint16_t btn_id = lv_msgbox_get_active_btn(mbox);

    if (btn_id == 0) {  // Paste button
        const String& content = Clipboard::paste();
        if (content.length() > 0) {
            // Insert at cursor position
            lv_textarea_add_text(screen->_text_area, content.c_str());
        }
    }

    lv_msgbox_close(mbox);
}

} // namespace LXMF
} // namespace UI

#endif // ARDUINO
