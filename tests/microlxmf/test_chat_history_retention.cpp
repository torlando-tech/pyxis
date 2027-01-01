// Behavioral regression for ChatScreen's live history index against the real
// microLXMF MessageStore hard-cap path. ChatScreen itself needs Arduino/LVGL,
// so ChatWindowAdapter is the faithful native seam: it performs the same
// vector erase, ChatWindow history append, rendered-row removal, and row-map
// bookkeeping as ChatScreen::add_message(). The store saves and evictions are
// real; no retention policy is reimplemented in the adapter.

#include "ChatWindow.h"

#include <LXMF/LXMessage.h>
#include <LXMF/MessageStore.h>
#include <microReticulum/Bytes.h>
#include <microReticulum/Utilities/OS.h>
#include <microStore/File.h>
#include <microStore/FileSystem.h>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <list>
#include <set>
#include <string>
#include <vector>

namespace {

using LXMF::LXMessage;
using LXMF::MAX_MESSAGES_PER_CONVERSATION;
using LXMF::MessageStore;
using RNS::Bytes;

// microStore's native POSIX filesystem opens the absolute /m and /conv paths
// directly. Prefix them so the real MessageStore uses an isolated temp dir.
class PrefixedFileImpl : public microStore::FileImpl {
public:
    explicit PrefixedFileImpl(int fd) : _fd(fd) {}
    ~PrefixedFileImpl() override {
        if (!_closed) close();
    }
    const char* name() const override { return ""; }
    size_t size() const override {
        struct stat st;
        return ::fstat(_fd, &st) == 0 ? static_cast<size_t>(st.st_size) : 0;
    }
    void close() override {
        if (!_closed) {
            ::close(_fd);
            _closed = true;
        }
    }
    int read() override {
        uint8_t byte = 0;
        return ::read(_fd, &byte, 1) == 1 ? byte : -1;
    }
    int peek() override { return -1; }
    size_t read(uint8_t* buffer, size_t size) override {
        const ssize_t count = ::read(_fd, buffer, size);
        return count < 0 ? 0 : static_cast<size_t>(count);
    }
    size_t write(uint8_t byte) override {
        return ::write(_fd, &byte, 1) == 1 ? 1 : 0;
    }
    size_t write(const uint8_t* buffer, size_t size) override {
        const ssize_t count = ::write(_fd, buffer, size);
        return count < 0 ? 0 : static_cast<size_t>(count);
    }
    int available() override { return 0; }
    size_t tell() override { return static_cast<size_t>(::lseek(_fd, 0, SEEK_CUR)); }
    long seek(uint32_t position, microStore::SeekMode mode) override {
        int whence = SEEK_SET;
        if (mode == microStore::SeekMode::SeekModeCur) whence = SEEK_CUR;
        if (mode == microStore::SeekMode::SeekModeEnd) whence = SEEK_END;
        return ::lseek(_fd, position, whence);
    }
    void flush() override {}
    bool isValid() const override { return !_closed && _fd >= 0; }

private:
    int _fd;
    bool _closed = false;
};

class PrefixedFSImpl : public microStore::FileSystemImpl {
public:
    explicit PrefixedFSImpl(const std::string& prefix) : _prefix(prefix) {
        std::filesystem::create_directories(prefix);
    }
    bool init(bool) override { return true; }
    bool format() override { return false; }
    microStore::File open(const char* path, microStore::File::Mode mode,
                          const bool create = false) override {
        (void)create;
        const std::string full = _prefix + path;
        int flags = 0;
        switch (mode) {
            case microStore::File::ModeRead: flags = O_RDONLY; break;
            case microStore::File::ModeWrite:
                flags = O_WRONLY | O_CREAT | O_TRUNC;
                break;
            case microStore::File::ModeAppend:
                flags = O_WRONLY | O_CREAT | O_APPEND;
                break;
            case microStore::File::ModeReadWrite:
                flags = O_RDWR | O_CREAT | O_TRUNC;
                break;
            case microStore::File::ModeReadAppend:
                flags = O_RDWR | O_CREAT | O_APPEND;
                break;
            default: return {};
        }
        if ((flags & O_CREAT) != 0) makeParents(full);
        const int fd = ::open(full.c_str(), flags, 0644);
        return fd < 0 ? microStore::File{} : microStore::File(new PrefixedFileImpl(fd));
    }
    bool exists(const char* path) override {
        struct stat st;
        return ::stat((_prefix + path).c_str(), &st) == 0;
    }
    bool remove(const char* path) override {
        return ::unlink((_prefix + path).c_str()) == 0;
    }
    bool rename(const char* from, const char* to) override {
        return ::rename((_prefix + from).c_str(), (_prefix + to).c_str()) == 0;
    }
    bool mkdir(const char* path) override {
        const std::string full = _prefix + path;
        return ::mkdir(full.c_str(), 0755) == 0 || errno == EEXIST;
    }
    bool rmdir(const char* path) override {
        return ::rmdir((_prefix + path).c_str()) == 0;
    }
    size_t size(const char* path) override {
        struct stat st;
        return ::stat((_prefix + path).c_str(), &st) == 0
                   ? static_cast<size_t>(st.st_size)
                   : 0;
    }
    bool isDirectory(const char* path) override {
        struct stat st;
        return ::stat((_prefix + path).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }
    std::list<std::string> listDirectory(
        const char* path, Callbacks::DirectoryListing callback = nullptr) override {
        std::list<std::string> result;
        DIR* directory = ::opendir((_prefix + path).c_str());
        if (!directory) return result;
        while (auto* entry = ::readdir(directory)) {
            if (entry->d_name[0] == '.') continue;
            if (callback) callback(entry->d_name);
            else result.push_back(entry->d_name);
        }
        ::closedir(directory);
        return result;
    }
    size_t storageSize() override { return 0; }
    size_t storageAvailable() override { return 0; }

private:
    void makeParents(const std::string& path) const {
        for (size_t slash = path.find('/', 1); slash != std::string::npos;
             slash = path.find('/', slash + 1)) {
            const std::string parent = path.substr(0, slash);
            if (!parent.empty()) ::mkdir(parent.c_str(), 0755);
        }
    }

    std::string _prefix;
};

class PrefixedFS : public microStore::FileSystem {
public:
    explicit PrefixedFS(const std::string& prefix)
        : microStore::FileSystem(new PrefixedFSImpl(prefix)) {}
};

Bytes makePayload(double timestamp, const std::string& content) {
    Bytes payload;
    payload.append(static_cast<uint8_t>(0x94));
    payload.append(static_cast<uint8_t>(0xcb));
    union { double value; uint64_t bits; } converted;
    converted.value = timestamp;
    for (int i = 7; i >= 0; --i) {
        payload.append(static_cast<uint8_t>((converted.bits >> (i * 8)) & 0xff));
    }
    payload.append(static_cast<uint8_t>(0xc4));
    payload.append(static_cast<uint8_t>(1));
    payload.append(static_cast<uint8_t>('t'));
    if (content.size() < 256) {
        payload.append(static_cast<uint8_t>(0xc4));
        payload.append(static_cast<uint8_t>(content.size()));
    } else {
        payload.append(static_cast<uint8_t>(0xc5));
        payload.append(static_cast<uint8_t>((content.size() >> 8) & 0xff));
        payload.append(static_cast<uint8_t>(content.size() & 0xff));
    }
    payload.append(reinterpret_cast<const uint8_t*>(content.data()), content.size());
    payload.append(static_cast<uint8_t>(0x80));
    return payload;
}

LXMessage makeMessage(const Bytes& peer, const Bytes& self, double timestamp,
                      const std::string& content) {
    Bytes raw;
    raw.append(self.data(), 16);
    raw.append(peer.data(), 16);
    for (int i = 0; i < 64; ++i) raw.append(static_cast<uint8_t>(0));
    const Bytes payload = makePayload(timestamp, content);
    raw.append(payload.data(), payload.size());
    LXMessage message = LXMessage::unpack_from_bytes(
        raw, LXMF::Type::Message::DIRECT, true);
    message.incoming(true);
    return message;
}

struct Item {
    Bytes message_hash;
    size_t history_index;
    bool delivered;
};

// Faithful ChatScreen adapter: only LVGL object creation/deletion is replaced
// by integer row IDs. All history/window operations are production code.
class ChatWindowAdapter {
public:
    void arrive(const LXMessage& message) {
        if (std::find(ui_history.begin(), ui_history.end(), message.hash()) !=
            ui_history.end()) {
            return;
        }
        // A live arrival invalidates an in-flight page. Keep only an empty
        // reverse recovery fill armed; its stale commit is still rejected.
        const bool keep_empty_recovery = window.messages().empty() &&
                                         fill_active && fill_reverse &&
                                         !window.at_newest();
        if (!keep_empty_recovery) {
            fill_active = false;
        }
        Item item{message.hash(), 0, false};
        ui_history.push_back(item.message_hash);
        size_t evicted_count = 0;
        std::vector<int> evicted_rows;
        const bool was_newest = window.history_appended(
            MAX_MESSAGES_PER_CONVERSATION, &evicted_count, &evicted_rows);
        if (evicted_count > 0) {
            ui_history.erase(ui_history.begin(), ui_history.begin() + evicted_count);
        }
        item.history_index = ui_history.size() - 1;
        for (int row : evicted_rows) live_rows.erase(row);
        size_t recovery_end = 0;
        if (!was_newest && evicted_count > 0 &&
            window.replacement_page(10, &recovery_end)) {
            fill_reverse = true;
            fill_target = recovery_end;
            fill_active = true;
        }
        if (was_newest) {
            const int row = next_row++;
            int evicted_row = -1;
            window.push_back(item, row, &evicted_row);
            if (evicted_row >= 0) live_rows.erase(evicted_row);
            live_rows.insert(row);
        }
    }

    bool olderPage(size_t batch = 10) {
        const size_t old_start = window.start();
        if (old_start == 0) {
            return false;
        }
        const size_t new_start = old_start > batch ? old_start - batch : 0;
        for (size_t i = old_start; i > new_start;) {
            --i;
            Item item{ui_history[i], i, false};
            const int row = next_row++;
            int evicted_row = -1;
            window.push_front(item, row, &evicted_row);
            if (evicted_row >= 0) live_rows.erase(evicted_row);
            live_rows.insert(row);
        }
        window.set_range(new_start, window.end(), window.all_count());
        return true;
    }

    // Main-loop update seam: a scheduled newer page is streamed without any
    // LVGL scroll event. Arrivals invalidate the active page just as
    // ChatScreen::add_message() does.
    void tick() {
        if (!fill_active || !fill_reverse) {
            return;
        }
        fill_active = false;
        if (window.end() >= fill_target) {
            return;
        }
        const size_t remaining = fill_target - window.end();
        const size_t count = remaining < 2 ? remaining : 2;
        const size_t new_end = window.end() + count;
        for (size_t i = window.end(); i < new_end; ++i) {
            Item item{ui_history[i], i, false};
            const int row = next_row++;
            int evicted_row = -1;
            window.push_back(item, row, &evicted_row);
            if (evicted_row >= 0) live_rows.erase(evicted_row);
            live_rows.insert(row);
        }
        window.set_range(window.start(), new_end, window.all_count());
        fill_active = window.end() < fill_target;
    }

    bool markDelivered(const Bytes& hash) {
        for (auto& item : window.messages()) {
            if (item.message_hash == hash) {
                item.delivered = true;
                int row = -1;
                return window.find_row(hash, row);
            }
        }
        return false;
    }

    Pyxis::Chat::ChatWindow<Item, int> window{50};
    std::vector<Bytes> ui_history;
    std::set<int> live_rows;
    int next_row = 1;
    bool fill_active = false;
    bool fill_reverse = false;
    size_t fill_target = 0;
};

#define CHECK(expression) \
    do { \
        if (!(expression)) { \
            std::cerr << "check failed at line " << __LINE__ << ": " \
                      << #expression << '\n'; \
            return 1; \
        } \
    } while (false)

}  // namespace

int main() {
    char root_template[] = "/tmp/pyxis-chat-retention-XXXXXX";
    char* root_path = ::mkdtemp(root_template);
    if (!root_path) {
        std::cerr << "mkdtemp failed\n";
        return 2;
    }
    const std::string root(root_path);
    const std::string hot_root = root + "/hot";
    const std::string archive_root = root + "/archive";
    std::filesystem::create_directories(hot_root);
    std::filesystem::create_directories(archive_root);

    try {
        PrefixedFS hot_fs(hot_root);
        PrefixedFS archive_fs(archive_root);
        RNS::Utilities::OS::register_filesystem(hot_fs);
        MessageStore store("/lxmf");
        store.set_archive_filesystem(archive_fs, "/lxmf-archive");

        Bytes peer;
        Bytes self;
        for (int i = 0; i < 16; ++i) {
            peer.append(static_cast<uint8_t>(0xa0 + i));
            self.append(static_cast<uint8_t>(0x50 + i));
        }

        ChatWindowAdapter adapter;
        std::set<std::string> evicted_hashes;
        for (int i = 0; i < 1000; ++i) {
            const std::vector<Bytes> before = store.get_messages_for_conversation(peer);
            LXMessage message = makeMessage(peer, self, 1700000000.0 + i,
                                            "msg-" + std::to_string(i));
            CHECK(store.save_message(message));
            const std::vector<Bytes> after = store.get_messages_for_conversation(peer);
            for (const auto& old : before) {
                bool still_present = false;
                for (const auto& current : after) {
                    if (old == current) {
                        still_present = true;
                        break;
                    }
                }
                if (!still_present) evicted_hashes.insert(old.toHex());
            }
            adapter.arrive(message);
        }

        const std::vector<Bytes> stored = store.get_messages_for_conversation(peer);
        std::cout << "real-store retention: arrivals=1000 stored=" << stored.size()
                  << " ui_index=" << adapter.ui_history.size()
                  << " window_all=" << adapter.window.all_count()
                  << " live_rows=" << adapter.live_rows.size()
                  << " deque=" << adapter.window.size()
                  << " hash_map=" << adapter.window.row_count() << '\n';
        CHECK(stored.size() == MAX_MESSAGES_PER_CONVERSATION);
        CHECK(store.get_message_count() == MAX_MESSAGES_PER_CONVERSATION);
        CHECK(adapter.ui_history.size() == stored.size());
        CHECK(adapter.window.all_count() == stored.size());
        CHECK(adapter.window.size() == adapter.window.row_count());
        CHECK(adapter.live_rows.size() == adapter.window.size());
        for (size_t i = 0; i < stored.size(); ++i) {
            CHECK(adapter.ui_history[i] == stored[i]);
        }
        for (const auto& hash : evicted_hashes) {
            for (const auto& current : stored) {
                CHECK(current.toHex() != hash);
            }
            for (const auto& current : adapter.ui_history) {
                CHECK(current.toHex() != hash);
            }
            for (const auto& entry : adapter.window.rows()) {
                CHECK(entry.first.toHex() != hash);
            }
        }

        // Router deduplication can expire while the message is still retained.
        // The real store accepts the duplicate save without changing its index;
        // the UI must likewise leave its history and rendered-row tracking alone.
        const LXMessage duplicate = store.load_message(stored.back());
        CHECK(duplicate.hash() == stored.back());
        CHECK(store.save_message(duplicate));
        CHECK(store.get_messages_for_conversation(peer) == stored);
        adapter.arrive(duplicate);
        CHECK(adapter.ui_history == stored);
        CHECK(adapter.window.all_count() == stored.size());
        CHECK(adapter.window.size() == adapter.window.row_count());
        CHECK(adapter.live_rows.size() == adapter.window.size());

        // Older retained history remains readable through the archive tier.
        CHECK(store.load_message_metadata(adapter.ui_history.front()).valid);
        const LXMessage oldest = store.load_message(adapter.ui_history.front());
        CHECK(oldest.hash() == adapter.ui_history.front());
        CHECK(store.load_message_content(adapter.ui_history.front()) ==
              "msg-" + std::to_string(1000 - MAX_MESSAGES_PER_CONVERSATION));
        CHECK(adapter.markDelivered(stored.back()));

        // View the oldest retained page, then keep arrivals coming while the
        // main-loop update seam runs. No scroll event or manual page request
        // is allowed to recover the window.
        for (int page = 0; page < 30 && adapter.window.start() > 0; ++page) {
            CHECK(adapter.olderPage());
        }
        std::cout << "empty-window before: rows=" << adapter.window.size()
                  << " range=[" << adapter.window.start() << ","
                  << adapter.window.end() << ") retained=" << adapter.ui_history.size()
                  << " at_newest=" << adapter.window.at_newest() << '\n';
        CHECK(adapter.window.size() == 50);
        CHECK(adapter.window.start() == 0);
        CHECK(!adapter.window.at_newest());

        for (int i = 0; i < 300; ++i) {
            LXMessage message = makeMessage(peer, self, 1700001000.0 + i,
                                            "sustained-" + std::to_string(i));
            CHECK(store.save_message(message));
            adapter.arrive(message);
            adapter.tick();
            CHECK(adapter.window.size() > 0);
            CHECK(adapter.window.start() <= adapter.window.end());
            CHECK(adapter.window.end() <= adapter.window.all_count());
        }
        const std::vector<Bytes> sustained = store.get_messages_for_conversation(peer);
        std::cout << "empty-window after: rows=" << adapter.window.size()
                  << " range=[" << adapter.window.start() << ","
                  << adapter.window.end() << ") retained=" << adapter.ui_history.size()
                  << " at_newest=" << adapter.window.at_newest() << '\n';
        CHECK(sustained.size() == MAX_MESSAGES_PER_CONVERSATION);
        CHECK(adapter.ui_history.size() == sustained.size());
        CHECK(adapter.window.all_count() == sustained.size());
        CHECK(adapter.window.size() > 0);
        CHECK(adapter.window.size() == adapter.window.row_count());
        CHECK(adapter.live_rows.size() == adapter.window.size());
        CHECK(adapter.window.start() <= adapter.window.end());
        CHECK(adapter.window.end() <= adapter.window.all_count());
        CHECK(adapter.window.start() == 0);
        CHECK(adapter.window.end() > 0);
    } catch (const std::exception& error) {
        std::cerr << "uncaught exception: " << error.what() << '\n';
        RNS::Utilities::OS::deregister_filesystem();
        std::filesystem::remove_all(root);
        return 2;
    }

    RNS::Utilities::OS::deregister_filesystem();
    std::filesystem::remove_all(root);
    std::cout << "chat history retention: real MessageStore test passed\n";
    return 0;
}
