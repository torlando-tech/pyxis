"""Contract checks for boundary-carrying deferred read acknowledgements."""
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
UI_DIR = REPO_ROOT / "lib/tdeck_ui/UI/LXMF"


def test_read_queue_uses_rendered_message_boundary():
    chat_header = (UI_DIR / "ChatScreen.h").read_text()
    chat = (UI_DIR / "ChatScreen.cpp").read_text()
    ui = (UI_DIR / "UIManager.cpp").read_text()
    list_header = (UI_DIR / "ConversationListScreen.h").read_text()
    conversation_list = (UI_DIR / "ConversationListScreen.cpp").read_text()

    assert "ReadAcknowledgement" in chat_header
    assert "std::vector<ReadAcknowledgement> _pending_mark_reads" in list_header
    assert "read_acknowledgement_is_current" in conversation_list
    assert "read_acknowledgement_allows_commit" in conversation_list
    assert "get_last_message_hash(request.peer_hash)" in conversation_list
    assert "get_messages_for_conversation(request.peer_hash)" in conversation_list
    assert "load_message_metadata" in conversation_list
    assert "_mark_read_callback(_peer_hash);" not in chat
    assert "request_mark_read(message.source_hash());" not in ui
    assert "request_mark_read(*peer_hash);" not in conversation_list


def test_opening_defers_read_until_unreadable_newest_page_is_visible():
    chat = (UI_DIR / "ChatScreen.cpp").read_text()
    header = (UI_DIR / "ChatScreen.h").read_text()
    conversation_list = (UI_DIR / "ConversationListScreen.cpp").read_text()
    click = conversation_list.split(
        "void ConversationListScreen::on_conversation_clicked", 1
    )[1].split("void ConversationListScreen::on_sync_clicked", 1)[0]

    # Opening must not acknowledge the stored tail or clear the badge before
    # any row has rendered. In particular, an unreadable newest row must leave
    # the conversation unread until a complete newest page is bottom-visible.
    assert "request_mark_read" not in click
    assert "clear_unread_badge" not in click
    assert "get_last_message_hash" not in click
    assert "_initial_read_pending" in header

    helper = chat.split("void ChatScreen::queue_initial_read_if_visible()", 1)[1].split(
        "void ChatScreen::show()", 1
    )[0]
    assert "_window.isNewestPageRendered()" in helper
    assert "lv_obj_get_scroll_bottom" in helper
    assert helper.index("_window.isNewestPageRendered()") < helper.index("_mark_read_callback(")
    assert helper.index("lv_obj_get_scroll_bottom") < helper.index("_mark_read_callback(")

    prepare = chat.split("void ChatScreen::prepare_conversation()", 1)[1].split(
        "void ChatScreen::refresh()", 1
    )[0]
    show = chat.split("void ChatScreen::show()", 1)[1].split(
        "void ChatScreen::hide()", 1
    )[0]
    assert prepare.index("scroll_to_bottom()") < prepare.index("queue_initial_read_if_visible()")
    assert show.index("scroll_to_bottom()") < show.index("queue_initial_read_if_visible()")


def test_only_committed_read_flush_schedules_conversation_refresh():
    list_header = (UI_DIR / "ConversationListScreen.h").read_text()
    conversation_list = (UI_DIR / "ConversationListScreen.cpp").read_text()
    ui = (UI_DIR / "UIManager.cpp").read_text()
    ui_header = (UI_DIR / "UIManager.h").read_text()

    assert "std::atomic<bool> _pending_conversation_refresh;" in ui_header
    assert "volatile bool _pending_conversation_refresh;" not in ui_header
    assert "bool flush_pending_mark_reads();" in list_header
    assert "bool ConversationListScreen::flush_pending_mark_reads()" in conversation_list
    assert "bool committed = false;" in conversation_list
    assert "committed = true;" in conversation_list
    assert "return committed;" in conversation_list

    update = ui.split("void UIManager::update()", 1)[1].split(
        "void UIManager::hide_all_screens()", 1
    )[0]
    assert "if (_conversation_list_screen->flush_pending_mark_reads()) {" in update
    flush = update.index("_conversation_list_screen->flush_pending_mark_reads()")
    assert update.index("_pending_conversation_refresh = true;", flush) > flush
