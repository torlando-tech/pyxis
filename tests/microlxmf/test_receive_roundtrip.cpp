#include <LXMF/LXMessage.h>
#include <LXMF/MessageStore.h>
#include <microReticulum/Bytes.h>
#include <microReticulum/Destination.h>
#include <microReticulum/Identity.h>
#include <microReticulum/Utilities/OS.h>
#include <microStore/File.h>
#include <microStore/FileSystem.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <list>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

// The receive test replaces the global C++ heap allocation functions so it
// can measure live-byte high water marks and inject one deterministic bad_alloc.
// This covers C++ allocations made by the test and the linked microLXMF /
// microReticulum objects. C allocations (including bz2/tlsf) are outside this
// probe; ASan/LSan still checks their allocation boundaries.
namespace allocation_probe {

union Header {
    std::max_align_t alignment;
    std::size_t size;
};

std::size_t live_bytes = 0;
std::size_t peak_live_bytes = 0;
std::size_t cumulative_bytes = 0;
std::size_t successful_allocations = 0;
std::size_t failed_allocations = 0;
long fail_after = -1;

bool should_fail() {
    if (fail_after == 0) {
        // Fail exactly one allocation, then allow error handling and rollback
        // to allocate normally.
        fail_after = -1;
        ++failed_allocations;
        return true;
    }
    if (fail_after > 0) {
        --fail_after;
    }
    return false;
}

std::size_t begin_measurement() {
    const std::size_t base = live_bytes;
    peak_live_bytes = live_bytes;
    cumulative_bytes = 0;
    successful_allocations = 0;
    failed_allocations = 0;
    return base;
}

struct Sample {
    std::size_t base;
    std::size_t peak_live;
    std::size_t retained_live;
    std::size_t cumulative;
    std::size_t allocations;
};

Sample end_measurement(std::size_t base) {
    return Sample{base, peak_live_bytes, live_bytes, cumulative_bytes,
                  successful_allocations};
}

void print_sample(const char* label, const Sample& sample) {
    const std::size_t peak_delta = sample.peak_live > sample.base
        ? sample.peak_live - sample.base : 0;
    const std::size_t retained_delta = sample.retained_live > sample.base
        ? sample.retained_live - sample.base : 0;
    std::cout << label
              << ": peak_allocation_bytes=" << peak_delta
              << " retained_bytes=" << retained_delta
              << " peak_live_bytes=" << sample.peak_live
              << " retained_live_bytes=" << sample.retained_live
              << " cumulative_allocated_bytes=" << sample.cumulative
              << " allocations=" << sample.allocations << '\n';
}

void fail_next_allocation() {
    fail_after = 0;
    failed_allocations = 0;
}

void disable_failures() {
    fail_after = -1;
}

}  // namespace allocation_probe

void* operator new(std::size_t size) {
    if (allocation_probe::should_fail()) {
        throw std::bad_alloc();
    }
    if (size > std::numeric_limits<std::size_t>::max() -
                   sizeof(allocation_probe::Header)) {
        throw std::bad_alloc();
    }
    void* raw = std::malloc(sizeof(allocation_probe::Header) + size);
    if (raw == nullptr) {
        throw std::bad_alloc();
    }
    auto* header = static_cast<allocation_probe::Header*>(raw);
    header->size = size;
    allocation_probe::live_bytes += size;
    allocation_probe::peak_live_bytes = std::max(
        allocation_probe::peak_live_bytes, allocation_probe::live_bytes);
    allocation_probe::cumulative_bytes += size;
    ++allocation_probe::successful_allocations;
    return header + 1;
}

void* operator new[](std::size_t size) {
    return ::operator new(size);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(size);
    } catch (...) {
        return nullptr;
    }
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return ::operator new[](size);
    } catch (...) {
        return nullptr;
    }
}

void operator delete(void* pointer) noexcept {
    if (pointer == nullptr) {
        return;
    }
    auto* header = static_cast<allocation_probe::Header*>(pointer) - 1;
    allocation_probe::live_bytes -= header->size;
    std::free(header);
}

void operator delete[](void* pointer) noexcept {
    ::operator delete(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept {
    ::operator delete(pointer);
}

void operator delete[](void* pointer, std::size_t) noexcept {
    ::operator delete[](pointer);
}

void operator delete(void* pointer, const std::nothrow_t&) noexcept {
    ::operator delete(pointer);
}

void operator delete[](void* pointer, const std::nothrow_t&) noexcept {
    ::operator delete[](pointer);
}

namespace {

using LXMF::LXMessage;
using LXMF::MessageStore;
using RNS::Bytes;

int g_failures = 0;

void check(bool condition, const std::string& description) {
    if (!condition) {
        std::cerr << "FAIL: " << description << '\n';
        ++g_failures;
    }
}

Bytes bytes_from_string(const std::string& value) {
    return Bytes(reinterpret_cast<const uint8_t*>(value.data()), value.size());
}

std::string string_from_bytes(const Bytes& value) {
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

// A real packed LXMF message, including a msgpack-encoded large binary field.
// The field key and value are already msgpack encoded because LXMessage's
// packRawBytes path preserves those spans verbatim.
Bytes make_large_field_key() {
    Bytes key;
    key.append(static_cast<uint8_t>(0xa5));  // fixstr, five bytes
    const char name[] = "large";
    key.append(reinterpret_cast<const uint8_t*>(name), 5);
    return key;
}

Bytes make_large_field_value() {
    constexpr std::size_t payload_size = 8192;
    Bytes value;
    value.append(static_cast<uint8_t>(0xc5));  // bin16
    value.append(static_cast<uint8_t>((payload_size >> 8) & 0xff));
    value.append(static_cast<uint8_t>(payload_size & 0xff));
    for (std::size_t i = 0; i < payload_size; ++i) {
        value.append(static_cast<uint8_t>((i * 31 + 7) & 0xff));
    }
    return value;
}

LXMessage make_real_message(RNS::Destination& destination,
                            RNS::Destination& source,
                            const Bytes& content,
                            double timestamp,
                            bool incoming,
                            const Bytes* large_field_value = nullptr) {
    Bytes title = bytes_from_string("receive");
    LXMessage original(destination, source, content, title,
                       LXMF::Type::Message::OPPORTUNISTIC);
    original.timestamp(timestamp);
    if (large_field_value != nullptr) {
        const Bytes key = make_large_field_key();
        check(original.fields_set(key, *large_field_value),
              "large field is accepted");
    }

    const Bytes packed = original.pack();
    LXMessage unpacked = LXMessage::unpack_from_bytes(
        packed, LXMF::Type::Message::OPPORTUNISTIC, true);
    unpacked.incoming(incoming);
    unpacked.state(LXMF::Type::Message::DELIVERED);

    check(unpacked.hash() == original.hash(), "pack/unpack preserves hash");
    check(unpacked.content() == content, "pack/unpack preserves content");
    check(unpacked.packed() == packed, "pack/unpack preserves packed bytes");
    if (large_field_value != nullptr) {
        const Bytes* decoded = unpacked.fields_get(make_large_field_key());
        check(decoded != nullptr && *decoded == *large_field_value,
              "pack/unpack preserves large field");
    }
    return unpacked;
}

void expect_loaded(const LXMessage& expected, const LXMessage& actual,
                   const std::string& label) {
    check(actual.hash() == expected.hash(), label + ": full hash");
    check(actual.content() == expected.content(), label + ": full content");
    check(actual.packed() == expected.packed(), label + ": packed bytes");
    check(actual.incoming() == expected.incoming(), label + ": incoming flag");
    check(actual.state() == expected.state(), label + ": message state");
    check(actual.timestamp() == expected.timestamp(), label + ": timestamp");
    check(actual.fields_count() == expected.fields_count(), label + ": field count");
    for (std::size_t i = 0; i < expected.fields_count(); ++i) {
        const LXMF::FieldEntry* expected_field = expected.field_at(i);
        const LXMF::FieldEntry* actual_field = actual.field_at(i);
        check(expected_field != nullptr && actual_field != nullptr &&
                  expected_field->key == actual_field->key &&
                  expected_field->value == actual_field->value,
              label + ": field " + std::to_string(i));
    }
}

void expect_metadata_and_content(MessageStore& store, const LXMessage& expected,
                                 const std::string& label) {
    const std::string content = string_from_bytes(expected.content());
    check(store.load_message_content(expected.hash()) == content,
          label + ": uncapped content accessor");
    const MessageStore::MessageMetadata metadata =
        store.load_message_metadata(expected.hash());
    check(metadata.valid, label + ": metadata is valid");
    check(metadata.hash == expected.hash(), label + ": metadata hash");
    check(metadata.content == content.substr(
              0, MessageStore::MESSAGE_METADATA_MAX_CONTENT),
          label + ": metadata display cap");
    check(metadata.incoming == expected.incoming(), label + ": metadata incoming");
    check(metadata.state == static_cast<int>(expected.state()),
          label + ": metadata state");
}

void expect_preview(MessageStore& store, const Bytes& peer,
                    const LXMessage& tail, const std::string& label) {
    std::string preview;
    double timestamp = 0.0;
    check(store.get_last_message_preview(peer, preview, timestamp),
          label + ": cached preview is available");
    const std::string content = string_from_bytes(tail.content());
    check(preview == content.substr(0, MessageStore::MAX_LAST_PREVIEW_LEN),
          label + ": preview is the bounded content prefix");
    check(timestamp == tail.timestamp(), label + ": preview timestamp");
}

// MessageStore uses SPIFFS-style absolute paths. Prefix them with an isolated
// POSIX temporary directory and optionally reject selected write opens.
namespace test_fs {

struct FailureState {
    bool message_temp_writes = false;
    bool index_writes = false;
};

class PrefixedFileImpl : public microStore::FileImpl {
private:
    int _fd;
    bool _closed;

public:
    explicit PrefixedFileImpl(int fd)
        : microStore::FileImpl(), _fd(fd), _closed(false) {}
    ~PrefixedFileImpl() override {
        if (!_closed) {
            close();
        }
    }
    const char* name() const override { return ""; }
    size_t size() const override {
        struct stat st;
        ::fstat(_fd, &st);
        return st.st_size;
    }
    void close() override {
        if (!_closed) {
            ::close(_fd);
            _closed = true;
        }
    }
    int read() override {
        uint8_t byte;
        return ::read(_fd, &byte, 1) == 1 ? byte : -1;
    }
    int peek() override { return -1; }
    size_t read(uint8_t* buffer, size_t size) override {
        const ssize_t result = ::read(_fd, buffer, size);
        return result < 0 ? 0 : static_cast<size_t>(result);
    }
    size_t write(uint8_t byte) override {
        return ::write(_fd, &byte, 1) == 1 ? 1 : 0;
    }
    size_t write(const uint8_t* buffer, size_t size) override {
        const ssize_t result = ::write(_fd, buffer, size);
        return result < 0 ? 0 : static_cast<size_t>(result);
    }
    int available() override { return 0; }
    size_t tell() override { return ::lseek(_fd, 0, SEEK_CUR); }
    long seek(uint32_t position, microStore::SeekMode mode) override {
        int whence = SEEK_SET;
        if (mode == microStore::SeekMode::SeekModeCur) {
            whence = SEEK_CUR;
        } else if (mode == microStore::SeekMode::SeekModeEnd) {
            whence = SEEK_END;
        }
        return ::lseek(_fd, position, whence);
    }
    void flush() override {}
    bool isValid() const override { return !_closed && _fd >= 0; }
};

class PrefixedFSImpl : public microStore::FileSystemImpl {
private:
    std::string _prefix;
    std::shared_ptr<FailureState> _failures;

    std::string full_path(const char* path) const {
        return _prefix + path;
    }

    void make_parents(const std::string& path) const {
        size_t position = 0;
        while ((position = path.find('/', position + 1)) != std::string::npos) {
            const std::string directory = path.substr(0, position);
            ::mkdir(directory.c_str(), 0755);
        }
    }

    bool reject_write(const char* path, microStore::File::Mode mode) const {
        if (mode == microStore::File::ModeRead) {
            return false;
        }
        const std::string name(path);
        if (_failures->index_writes && name == "/conv.tmp") {
            return true;
        }
        return _failures->message_temp_writes &&
               name.rfind("/m/", 0) == 0 && name.size() >= 4 &&
               name.compare(name.size() - 4, 4, ".tmp") == 0;
    }

public:
    PrefixedFSImpl(const std::string& prefix,
                   const std::shared_ptr<FailureState>& failures)
        : _prefix(prefix), _failures(failures) {
        ::mkdir(prefix.c_str(), 0755);
    }
    bool init(bool = true) override { return true; }
    bool format() override { return false; }
    microStore::File open(const char* path, microStore::File::Mode mode,
                          const bool = false) override {
        if (reject_write(path, mode)) {
            return {};
        }
        const std::string full = full_path(path);
        int flags;
        switch (mode) {
            case microStore::File::ModeRead:
                flags = O_RDONLY;
                break;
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
            default:
                return {};
        }
        if ((flags & O_CREAT) != 0) {
            make_parents(full);
        }
        const int fd = ::open(full.c_str(), flags, 0644);
        if (fd == -1) {
            return {};
        }
        return microStore::File(new PrefixedFileImpl(fd));
    }
    bool exists(const char* path) override {
        struct stat st;
        return ::stat(full_path(path).c_str(), &st) == 0;
    }
    bool remove(const char* path) override {
        return ::unlink(full_path(path).c_str()) == 0;
    }
    bool rename(const char* from, const char* to) override {
        return ::rename(full_path(from).c_str(), full_path(to).c_str()) == 0;
    }
    bool mkdir(const char* path) override {
        const std::string full = full_path(path);
        make_parents(full);
        return ::mkdir(full.c_str(), 0755) == 0 || errno == EEXIST;
    }
    bool rmdir(const char* path) override {
        return ::rmdir(full_path(path).c_str()) == 0;
    }
    size_t size(const char* path) override {
        struct stat st;
        if (::stat(full_path(path).c_str(), &st) != 0) {
            return 0;
        }
        return st.st_size;
    }
    bool isDirectory(const char* path) override {
        struct stat st;
        if (::stat(full_path(path).c_str(), &st) != 0) {
            return false;
        }
        return S_ISDIR(st.st_mode);
    }
    std::list<std::string> listDirectory(
        const char* path, Callbacks::DirectoryListing callback = nullptr) override {
        std::list<std::string> result;
        DIR* directory = ::opendir(full_path(path).c_str());
        if (directory == nullptr) {
            return result;
        }
        while (auto* entry = ::readdir(directory)) {
            if (entry->d_name[0] == '.') {
                continue;
            }
            if (callback != nullptr) {
                callback(entry->d_name);
            } else {
                result.push_back(entry->d_name);
            }
        }
        ::closedir(directory);
        return result;
    }
    size_t storageSize() override { return 0; }
    size_t storageAvailable() override { return 0; }
};

class PrefixedFS : public microStore::FileSystem {
private:
    std::shared_ptr<FailureState> _failures;

    PrefixedFS(const std::string& prefix,
               std::shared_ptr<FailureState> failures)
        : microStore::FileSystem(new PrefixedFSImpl(prefix, failures)),
          _failures(std::move(failures)) {}

public:
    explicit PrefixedFS(const std::string& prefix)
        : PrefixedFS(prefix, std::make_shared<FailureState>()) {}

    void fail_message_temp_writes(bool enabled) {
        _failures->message_temp_writes = enabled;
    }
    void fail_index_writes(bool enabled) {
        _failures->index_writes = enabled;
    }
};

}  // namespace test_fs

class TempDir {
public:
    std::string path;

    TempDir() {
        char pattern[] = "/tmp/pyxis-microlxmf-receive-XXXXXX";
        char* created = ::mkdtemp(pattern);
        if (created == nullptr) {
            throw std::runtime_error("mkdtemp failed");
        }
        path = created;
    }

    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

std::vector<std::string> directory_entries(const std::string& path) {
    std::vector<std::string> result;
    DIR* directory = ::opendir(path.c_str());
    if (directory == nullptr) {
        return result;
    }
    while (auto* entry = ::readdir(directory)) {
        if (entry->d_name[0] != '.') {
            result.emplace_back(entry->d_name);
        }
    }
    ::closedir(directory);
    return result;
}

size_t message_file_count(const std::string& root) {
    return directory_entries(root + "/m").size();
}

bool has_transaction_artifacts(const std::string& root) {
    const auto has_suffix = [](const std::string& name, const char* suffix) {
        const std::string ending(suffix);
        return name.size() >= ending.size() &&
               name.compare(name.size() - ending.size(), ending.size(), ending) == 0;
    };
    for (const std::string& name : directory_entries(root)) {
        if (has_suffix(name, ".tmp") || has_suffix(name, ".bak")) {
            return true;
        }
    }
    for (const std::string& name : directory_entries(root + "/m")) {
        if (has_suffix(name, ".tmp") || has_suffix(name, ".bak")) {
            return true;
        }
    }
    return false;
}

void run_roundtrip(RNS::Destination& destination, RNS::Destination& source,
                   const LXMessage& escaped, const LXMessage& long_message) {
    TempDir temp;
    test_fs::PrefixedFS filesystem(temp.path);
    RNS::Utilities::OS::register_filesystem(filesystem);
    const Bytes peer = source.hash();

    {
        MessageStore store("/lxmf");
        const std::size_t base = allocation_probe::begin_measurement();
        const bool saved = store.save_message(escaped);
        const allocation_probe::Sample sample =
            allocation_probe::end_measurement(base);
        allocation_probe::print_sample("large-field save", sample);
        check(saved, "real escaped message and large field save");
        check(sample.allocations > 0, "allocation probe observed save allocations");
        check(sample.peak_live >= sample.retained_live,
              "peak live bytes are separate from retained live bytes");
        expect_preview(store, peer, escaped, "escaped saved preview");
        check(store.save_message(long_message), "long message save");
        expect_preview(store, peer, long_message, "long saved preview");
        check(store.get_message_count() == 2, "two messages retained");
        check(store.get_conversation_count() == 1, "one conversation retained");
        check(store.get_conversation_unread_count(peer) == 2,
              "incoming messages are unread before reopen");
        check(store.get_unread_count() == 2, "global unread count before reopen");
    }

    {
        MessageStore reopened("/lxmf");
        check(reopened.get_message_count() == 2, "message count survives reopen");
        check(reopened.get_conversation_count() == 1,
              "conversation count survives reopen");
        check(reopened.get_conversation_unread_count(peer) == 2,
              "unread count survives reopen");
        check(reopened.get_unread_count() == 2,
              "global unread count survives reopen");
        expect_loaded(escaped, reopened.load_message(escaped.hash()),
                      "escaped reopen");
        expect_loaded(long_message, reopened.load_message(long_message.hash()),
                      "long reopen");
        expect_metadata_and_content(reopened, escaped, "escaped metadata");
        expect_metadata_and_content(reopened, long_message, "long metadata");
        expect_preview(reopened, peer, long_message, "reopened preview");
        reopened.mark_conversation_read(peer);
        check(reopened.get_conversation_unread_count(peer) == 0,
              "mark read clears conversation unread count");
    }

    {
        MessageStore reopened_read("/lxmf");
        check(reopened_read.get_conversation_unread_count(peer) == 0,
              "read state survives another reopen");
        check(reopened_read.get_unread_count() == 0,
              "global read state survives another reopen");
    }

    RNS::Utilities::OS::deregister_filesystem();
}

void run_write_recovery(RNS::Destination& destination,
                        RNS::Destination& source) {
    TempDir temp;
    test_fs::PrefixedFS filesystem(temp.path);
    RNS::Utilities::OS::register_filesystem(filesystem);
    const Bytes large_value = make_large_field_value();
    LXMessage failed = make_real_message(
        destination, source, bytes_from_string("failed write recovery"),
        1700000100.0, true, &large_value);
    LXMessage subsequent = make_real_message(
        destination, source, bytes_from_string("subsequent successful save"),
        1700000101.0, true);
    const Bytes peer = source.hash();

    {
        MessageStore store("/lxmf");
        filesystem.fail_message_temp_writes(true);
        bool result = store.save_message(failed);
        filesystem.fail_message_temp_writes(false);
        check(!result, "temporary payload write failure is reported");
        check(store.get_message_count() == 0,
              "payload write failure leaves no message entry");
        check(store.get_conversation_count() == 0,
              "payload write failure leaves no conversation entry");
        check(message_file_count(temp.path) == 0,
              "payload write failure leaves no payload file");

        check(store.save_message(failed),
              "same message saves after temporary write recovery");
        // Change only the persisted state so a rollback that leaves the
        // replacement payload behind cannot pass the content comparison.
        LXMessage replacement = failed;
        replacement.state(LXMF::Type::Message::FAILED);
        check(replacement.state() != failed.state(),
              "replacement fixture changes persisted state");
        filesystem.fail_index_writes(true);
        result = store.save_message(replacement);
        filesystem.fail_index_writes(false);
        check(!result, "index write failure is reported after payload commit");
        check(store.get_message_count() == 1,
              "index rollback preserves the original message entry");
        check(store.get_conversation_count() == 1,
              "index rollback preserves the original conversation");
        const LXMessage rolled_back = store.load_message(failed.hash());
        check(rolled_back.content() == failed.content(),
              "index rollback restores the original payload");
        check(rolled_back.state() == failed.state(),
              "index rollback restores the original message state");
        check(message_file_count(temp.path) == 1,
              "index rollback leaves no phantom payload");
        check(!has_transaction_artifacts(temp.path),
              "index rollback leaves no temporary or backup artifacts");

        check(store.save_message(subsequent),
              "subsequent message saves after index write recovery");
        check(store.get_message_count() == 2,
              "only the successful subsequent message was added");
    }

    {
        MessageStore reopened("/lxmf");
        check(reopened.get_message_count() == 2,
              "reopen contains exactly the successful writes");
        check(reopened.get_conversation_unread_count(peer) == 2,
              "reopen unread state matches successful writes");
        expect_loaded(failed, reopened.load_message(failed.hash()),
                      "recovered original");
        expect_loaded(subsequent, reopened.load_message(subsequent.hash()),
                      "subsequent successful write");
        check(!has_transaction_artifacts(temp.path),
              "reopen has no transaction artifacts");
    }

    RNS::Utilities::OS::deregister_filesystem();
}

void run_allocation_recovery(RNS::Destination& destination,
                             RNS::Destination& source) {
    TempDir temp;
    test_fs::PrefixedFS filesystem(temp.path);
    RNS::Utilities::OS::register_filesystem(filesystem);
    const Bytes large_value = make_large_field_value();
    LXMessage message = make_real_message(
        destination, source, bytes_from_string("allocation failure recovery"),
        1700000200.0, true, &large_value);

    {
        MessageStore store("/lxmf");
        allocation_probe::fail_next_allocation();
        bool returned = false;
        bool caught_bad_alloc = false;
        try {
            returned = store.save_message(message);
        } catch (const std::bad_alloc&) {
            caught_bad_alloc = true;
        }
        allocation_probe::disable_failures();
        check(allocation_probe::failed_allocations == 1,
              "deterministic allocation failure was injected");
        check(!returned || caught_bad_alloc,
              "allocation failure is reported by save_message");
        check(store.get_message_count() == 0,
              "allocation failure leaves no phantom message entry");
        check(store.get_conversation_count() == 0,
              "allocation failure leaves no phantom conversation entry");
        check(message_file_count(temp.path) == 0,
              "allocation failure leaves no phantom payload");
        check(!has_transaction_artifacts(temp.path),
              "allocation failure leaves no transaction artifacts");
        check(store.save_message(message),
              "same message saves after allocation failure recovery");
    }

    {
        MessageStore reopened("/lxmf");
        check(reopened.get_message_count() == 1,
              "reopen contains only the successful allocation-recovery save");
        expect_loaded(message, reopened.load_message(message.hash()),
                      "allocation recovery reopen");
    }

    RNS::Utilities::OS::deregister_filesystem();
}

}  // namespace

int main() {
    RNS::Identity source_identity;
    RNS::Identity destination_identity;
    RNS::Destination source(
        source_identity, RNS::Type::Destination::IN,
        RNS::Type::Destination::SINGLE, "lxmf", "delivery");
    RNS::Destination destination(
        destination_identity, RNS::Type::Destination::OUT,
        RNS::Type::Destination::SINGLE, "lxmf", "delivery");

    const Bytes large_value = make_large_field_value();
    const std::string escaped_text =
        "escaped \"quote\" \\ slash\nsecond\tline \xE2\x98\x83";
    LXMessage escaped = make_real_message(
        destination, source, bytes_from_string(escaped_text),
        1700000000.0, true, &large_value);
    const std::string long_text(700, 'L');
    LXMessage long_message = make_real_message(
        destination, source, bytes_from_string(long_text),
        1700000001.0, true);

    run_roundtrip(destination, source, escaped, long_message);
    run_write_recovery(destination, source);
    run_allocation_recovery(destination, source);

    if (g_failures != 0) {
        std::cerr << "microLXMF receive store roundtrip: " << g_failures
                  << " failure(s)\n";
        return EXIT_FAILURE;
    }
    std::cout << "microLXMF receive store roundtrip: passed\n";
    return EXIT_SUCCESS;
}
