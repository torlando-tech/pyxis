"""Source-level contracts for opening a conversation at its newest message."""
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
CHAT_CPP = REPO_ROOT / "lib/tdeck_ui/UI/LXMF/ChatScreen.cpp"
CHAT_H = REPO_ROOT / "lib/tdeck_ui/UI/LXMF/ChatScreen.h"
UI_MANAGER = REPO_ROOT / "lib/tdeck_ui/UI/LXMF/UIManager.cpp"


def function_body(source: str, signature: str, next_signature: str) -> str:
    start = source.index(signature)
    end = source.index(next_signature, start)
    return source[start:end]


def test_initial_background_fill_stays_at_newest_message():
    source = CHAT_CPP.read_text()
    header = CHAT_H.read_text()
    prepare = function_body(source, "void ChatScreen::prepare_conversation()", "void ChatScreen::refresh()")
    tick = function_body(source, "void ChatScreen::tick_background_fill()", "void ChatScreen::load_more_messages(")
    on_scroll = function_body(source, "void ChatScreen::on_scroll(", "lv_obj_t* ChatScreen::create_message_bubble(")
    assert "void ChatScreen::scroll_to_bottom()" in source
    helper = function_body(source, "void ChatScreen::scroll_to_bottom()", "void ChatScreen::on_scroll(")

    assert "std::atomic<bool> _keep_bottom_during_background_fill" in header
    assert "void scroll_to_bottom();" in header
    assert helper.index("lv_obj_update_layout(_message_list)") < helper.index(
        "lv_obj_scroll_to_y(_message_list, LV_COORD_MAX, LV_ANIM_OFF)"
    )
    assert "_window.beginNewestPage(_bg_fill_target, _all_message_hashes.size());" in prepare

    # Cold-open I/O (identity recall, display name, message index, per-message
    # metadata) runs on the main loop in prepare_conversation, between the
    # guard lock and the commit lock — never inside a held LVGL lock, so a
    # slow LittleFS open can't hold the mutex past the 5s deadlock guard.
    i_io = prepare.index("Identity::recall_app_data")
    i_index = prepare.index("get_messages_for_conversation")
    i_meta = prepare.index("load_message_metadata")
    i_commit_lock = prepare.index("commit, brief LVGL lock")
    i_rows = prepare.index("create_message_bubble(item)")
    i_target = prepare.index("_bg_fill_target =")
    i_keep = prepare.index("_keep_bottom_during_background_fill.store(initial_fill_active)")
    i_activate = prepare.index("_bg_fill_active.store(initial_fill_active)")
    i_bottom = prepare.index("scroll_to_bottom()")
    assert i_commit_lock < i_rows < i_target < i_keep < i_activate < i_bottom
    assert i_io < i_index < i_meta < i_commit_lock
    # refresh() must not do the slow store reads itself (it just re-arms the
    # prepare; the main loop does the I/O off-lock).
    refresh = function_body(source, "void ChatScreen::refresh()", "void ChatScreen::tick_background_fill()")
    assert "load_message_metadata" not in refresh
    assert "get_messages_for_conversation" not in refresh

    load = tick.index("load_more_messages(")
    keep_check = tick.index("if (_keep_bottom_during_background_fill.load())")
    bottom_after_fill = tick.index("scroll_to_bottom()", keep_check)
    assert load < keep_check < bottom_after_fill

    user_fill = on_scroll.index("_bg_fill_active.store(true)")
    stop_pinning = on_scroll.index("_keep_bottom_during_background_fill.store(false)")
    assert stop_pinning < user_fill


def test_reverse_page_commit_never_requests_read():
    source = CHAT_CPP.read_text()
    header = CHAT_H.read_text()
    ui_source = UI_MANAGER.read_text()

    load = function_body(
        source,
        "void ChatScreen::load_more_messages(",
        "void ChatScreen::scroll_to_bottom()",
    )
    add = function_body(
        source,
        "bool ChatScreen::add_message(",
        "void ChatScreen::update_message_status(",
    )

    # A live arrival still returns false without requesting read while an
    # older window is rendered. The existing immediate-arrival path in
    # UIManager remains responsible for that case.
    assert "using MarkReadCallback = std::function<void(const ReadAcknowledgement&)>;" in header
    assert "void set_mark_read_callback(MarkReadCallback callback);" in header
    assert "_mark_read_callback" not in add

    # Reaching the newest hash in a reverse commit is not a visibility event.
    # Read acknowledgement belongs solely to on_scroll's user-driven path.
    assert "_mark_read_callback" not in load
    assert "isNewestPageRendered" not in load

    # The callback is a queue request, not a store write. UIManager admits it
    # only while the same peer's chat route is visible, so a stale or hidden
    # page cannot clear another conversation's unread badge.
    setup_start = ui_source.index("    _chat_screen->set_mark_read_callback(")
    setup_end = ui_source.index("    _chat_screen->set_send_message_callback(", setup_start)
    callback_setup = ui_source[setup_start:setup_end]
    assert "if (_navigation.current() == Route::CHAT &&" in callback_setup
    assert "_current_peer_hash == request.peer_hash" in callback_setup
    assert "_conversation_list_screen->request_mark_read(request);" in callback_setup


def test_user_newer_page_preserves_viewport_anchor():
    source = CHAT_CPP.read_text()
    on_scroll = function_body(source, "void ChatScreen::on_scroll(", "lv_obj_t* ChatScreen::create_message_bubble(")

    # A cold-open fill opts into bottom pinning in prepare_conversation(). A
    # user paging newer from a bounded older window must instead keep the
    # surviving row anchor through load_more_messages()' restoration path.
    reverse_page = on_scroll[on_scroll.index("    } else if (decision.load_newer) {"):]
    assert "screen->_keep_bottom_during_background_fill.store(false);" in reverse_page
    assert "screen->_keep_bottom_during_background_fill.store(true);" not in reverse_page
    assert "screen->_window.beginNewestPage(page_start, screen->_bg_fill_target);" in reverse_page


def test_user_scroll_to_current_newest_bottom_queues_mark_read():
    source = CHAT_CPP.read_text()
    on_scroll = function_body(source, "void ChatScreen::on_scroll(", "lv_obj_t* ChatScreen::create_message_bubble(")

    # LVGL supplies an input device for a user scroll-end event, but NULL for
    # programmatic bottom-scroll and anchor-restoration events. Only the user
    # event may acknowledge the conversation after the newest row is reached.
    decision = on_scroll.index("const auto decision = Pyxis::Chat::makeChatScrollDecision(")
    assert "user_driven, at_top, at_bottom," in on_scroll[decision:]
    assert "screen->_window.isNewestPageRendered())" in on_scroll[decision:]
    callback = on_scroll.index("ReadAcknowledgement{screen->_peer_hash,", decision)
    # The range can reach the newest hash even when metadata was skipped. The
    # helper must prove that every page row is present, including earlier
    # batches, and the actual last row must be the newest row.
    assert "decision.acknowledge_read" in on_scroll[decision:callback]
    assert "messages().back().history_index" in on_scroll[decision:callback]
    # When both edges are true, acknowledge first but retain older paging.
    assert callback < on_scroll.index("if (decision.load_older) {", decision)
    assert "if (decision.load_older) {" in on_scroll[callback:]
    assert "if (decision.load_newer) {" in on_scroll[callback:]


def test_window_paging_uses_bounded_rows_and_invalidates_live_arrivals():
    source = CHAT_CPP.read_text()
    header = CHAT_H.read_text()
    load = function_body(source, "void ChatScreen::load_more_messages(", "void ChatScreen::scroll_to_bottom()")
    add = function_body(
        source,
        "bool ChatScreen::add_message(",
        "void ChatScreen::update_message_status(",
    )
    on_scroll = function_body(source, "void ChatScreen::on_scroll(", "lv_obj_t* ChatScreen::create_message_bubble(")

    assert "ChatWindow<MessageItem, lv_obj_t*> _window" in header
    assert "_window.push_front" in load
    assert "_window.push_back" in load
    assert "lv_obj_get_scroll_bottom" in add
    assert "lv_obj_get_scroll_bottom" in on_scroll
    assert "lv_obj_get_y" in load
    assert "anchor_row" in load
    assert "lv_obj_get_content_height(_message_list)" not in load
    assert "lv_obj_get_content_height(_message_list)" not in add
    assert "_bg_fill_reverse.store(true)" in on_scroll
    assert "_all_message_hashes.push_back" in add
    assert "_window.history_appended" in add
    assert "::LXMF::MAX_MESSAGES_PER_CONVERSATION" in add
    assert "_fill_generation++" in add
    assert "_window.find_row" in source
    assert "_window.beginNewestPage(_window.end(), recovery_end);" in add


def test_add_message_reports_only_actual_row_rendering():
    source = CHAT_CPP.read_text()
    header = CHAT_H.read_text()
    add = function_body(
        source,
        "bool ChatScreen::add_message(",
        "void ChatScreen::update_message_status(",
    )

    assert "bool add_message(const ::LXMF::LXMessage& message, bool outgoing);" in header
    assert "return false;" in add
    assert "std::find(_all_message_hashes.begin()" in add
    # A newest range does not imply a visible viewport. The return value used
    # by UIManager still reports a visible row; UIManager separately requires
    # the complete newest page before clearing the unread badge.
    assert "const bool visible_newest = was_newest && was_at_bottom;" in add
    assert "if (visible_newest)" in add
    assert "return visible_newest;" in add
    assert "return was_newest;" not in add
    assert "newestPageRendered" in header
    assert "_resume_newest_forward_fill" in add
    assert "_bg_fill_target - evicted_history" in add


def test_cold_open_arrival_retries_and_rejects_stale_ticks():
    source = CHAT_CPP.read_text()
    header = CHAT_H.read_text()
    tick = function_body(source, "void ChatScreen::tick_background_fill()", "void ChatScreen::load_more_messages(")
    add = function_body(
        source,
        "bool ChatScreen::add_message(",
        "void ChatScreen::update_message_status(",
    )
    on_scroll = function_body(source, "void ChatScreen::on_scroll(", "lv_obj_t* ChatScreen::create_message_bubble(")
    load = function_body(source, "void ChatScreen::load_more_messages(", "void ChatScreen::scroll_to_bottom()")

    assert "std::atomic<bool> _resume_newest_forward_fill" in header
    assert "std::atomic<bool> _deferred_newest_read" in header
    assert "_resume_newest_forward_fill.load()" in load
    assert "items.size() > _window.capacity() - _window.size()" in load
    assert "_window.rebaseNewestPage(_window.start(), _window.end());" in load
    assert "_deferred_newest_read.store(" in add
    assert "stop_forward_fill();" in tick
    assert "lv_obj_get_scroll_bottom(_message_list) <= 5" in source
    assert "ReadAcknowledgement{_peer_hash, _window.messages().back().message_hash}" in source
    assert "generation = _fill_generation;" in tick
    assert tick.count("_fill_generation != generation") == 2
    assert "reverse != _bg_fill_reverse.load()" in tick
    assert "_resume_newest_forward_fill.load()" in add
    assert "if (!keep_empty_recovery && !resume_forward_fill)" in add
    assert "_bg_fill_target - evicted_history" in add
    assert "_resume_newest_forward_fill.store(false);" in on_scroll


def test_show_resolves_hidden_layout_before_presenting_newest_message():
    source = CHAT_CPP.read_text()
    show = function_body(source, "void ChatScreen::show()", "void ChatScreen::hide()")
    unhide = show.index("lv_obj_clear_flag(_screen, LV_OBJ_FLAG_HIDDEN)")
    bottom = show.index("scroll_to_bottom()")
    assert unhide < bottom


def test_empty_reverse_recovery_rearms_before_stopping():
    source = CHAT_CPP.read_text()
    tick = function_body(source, "void ChatScreen::tick_background_fill()", "void ChatScreen::load_more_messages(")
    load = function_body(source, "void ChatScreen::load_more_messages(", "void ChatScreen::scroll_to_bottom()")

    # Retention can empty the rendered window while older rows are being
    # viewed. If every metadata entry in a recovery page is invalid, the
    # committed page must arm the next retained page rather than waiting for
    # a scroll event from an empty LVGL list.
    reverse_commit = load[load.rindex("    if (reverse) {"):]
    assert "_window.replacement_page(MESSAGES_PER_PAGE, &recovery_end)" in reverse_commit
    assert "_window.beginNewestPage(_window.end(), recovery_end);" in reverse_commit
    assert "_bg_fill_target = recovery_end" in reverse_commit
    assert "_bg_fill_active.store(true)" in reverse_commit
    assert reverse_commit.index("_bg_fill_target = recovery_end") < reverse_commit.index(
        "_bg_fill_active.store(true)"
    )
    assert reverse_commit.index("_window.replacement_page") < reverse_commit.index(
        "_loading_more = false"
    )

    # The tick must stop against the re-armed target, not the stale snapshot.
    reverse_load = tick.rindex("load_more_messages(")
    after_load = tick[reverse_load:]
    assert "fill_target = _bg_fill_target" in after_load
    assert after_load.index("fill_target = _bg_fill_target") < after_load.index(
        "if (window_end >= fill_target)"
    )
