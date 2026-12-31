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
