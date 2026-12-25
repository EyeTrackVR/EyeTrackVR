#include "platform/zip.hpp"

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include <miniz.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <utility>

#include "platform/os.hpp"

namespace etvr::zip {
namespace {

struct FileCloser {
    void operator()(FILE* file) const { std::fclose(file); }
};
using File = std::unique_ptr<FILE, FileCloser>;

File open_file(const paths::fs::path& file, const char* mode) {
#ifdef _WIN32
    return File(_wfopen(file.c_str(), std::wstring(mode, mode + std::strlen(mode)).c_str()));
#else
    return File(std::fopen(file.c_str(), mode));
#endif
}

int64_t tell(FILE* file) {
#ifdef _WIN32
    return _ftelli64(file);
#else
    return ftello(file);
#endif
}
bool seek(FILE* file, uint64_t offset) {
#ifdef _WIN32
    return _fseeki64(file, static_cast<int64_t>(offset), SEEK_SET) == 0;
#else
    return fseeko(file, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

}  // namespace

// ---- Reading

struct Reader::Impl {
    File file;
    std::string_view memory;
    mz_zip_archive archive{};
    std::vector<Entry> entries;

    ~Impl() { mz_zip_reader_end(&archive); }

    [[noreturn]] void fail() {
        const mz_zip_error error = mz_zip_get_last_error(&archive);
        // Data that ends too early is a failure without a code
        throw Error(std::string("Bad ZIP archive: ") + mz_zip_get_error_string(error == MZ_ZIP_NO_ERROR ? MZ_ZIP_DECOMPRESSION_FAILED : error));
    }

    static size_t read_memory(void* impl, mz_uint64 offset, void* out, size_t size) {
        auto* self = static_cast<Impl*>(impl);
        const std::string_view bytes = self->memory;
        offset += mz_zip_get_archive_file_start_offset(&self->archive);  // not 0 when something else comes before the archive
        if (offset >= bytes.size()) return 0;
        return bytes.copy(static_cast<char*>(out), size, static_cast<size_t>(offset));
    }

    void read_directory() {
        const mz_uint count = mz_zip_reader_get_num_files(&archive);
        entries.reserve(count);
        for (mz_uint i = 0; i < count; ++i) {
            mz_zip_archive_file_stat stat;
            if (!mz_zip_reader_file_stat(&archive, i, &stat)) fail();
            Entry entry;
            entry.index = i;
            std::vector<char> name(mz_zip_reader_get_filename(&archive, i, nullptr, 0) + size_t{1});
            mz_zip_reader_get_filename(&archive, i, name.data(), static_cast<mz_uint>(name.size()));
            entry.name = name.data();
            entry.size = stat.m_uncomp_size;
            entry.method = stat.m_method;
            entry.directory = !entry.name.empty() && entry.name.back() == '/';
            entry.symlink = ((stat.m_external_attr >> 16) & 0170000) == 0120000;
            entry.encrypted = stat.m_is_encrypted != 0;
            entries.push_back(std::move(entry));
        }
    }
};

Reader::Reader(const paths::fs::path& file) : impl_(std::make_unique<Impl>()) {
    impl_->file = open_file(file, "rb");
    if (!impl_->file) throw Error("Cannot open the ZIP archive " + paths::to_utf8(file));
    if (!mz_zip_reader_init_cfile(&impl_->archive, impl_->file.get(), 0, MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY)) impl_->fail();
    impl_->read_directory();
}

Reader::Reader(InMemory archive) : impl_(std::make_unique<Impl>()) {
    // Not mz_zip_reader_init_mem(): with it, reading a member whose data ends too early never returns
    impl_->memory = archive.bytes;
    impl_->archive.m_pRead = Impl::read_memory;
    impl_->archive.m_pIO_opaque = impl_.get();
    if (!mz_zip_reader_init(&impl_->archive, archive.bytes.size(), MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY)) impl_->fail();
    impl_->read_directory();
}

Reader::~Reader() = default;

const std::vector<Entry>& Reader::entries() const { return impl_->entries; }

void Reader::read(const Entry& entry, const std::function<void(std::string_view block)>& sink) {
    mz_zip_reader_extract_iter_state* started = mz_zip_reader_extract_iter_new(&impl_->archive, entry.index, 0);
    if (!started) impl_->fail();
    std::unique_ptr<mz_zip_reader_extract_iter_state, decltype(&mz_zip_reader_extract_iter_free)> state(started, mz_zip_reader_extract_iter_free);
    const std::unique_ptr<char[]> block(new char[kBlock]);
    uint64_t left = impl_->entries.at(entry.index).size;
    while (const size_t count = mz_zip_reader_extract_iter_read(state.get(), block.get(), kBlock)) {
        if (count > left) throw Error("Bad ZIP archive: " + entry.name + " is larger than declared");
        left -= count;
        sink({block.get(), count});
    }
    if (!mz_zip_reader_extract_iter_free(state.release())) impl_->fail();  // checks the size and the CRC
}

// ---- Writing. By hand but for the compression: miniz can't store a Unix mode, and Python's zip64 choices are kept

namespace {

constexpr uint64_t kZip64Limit = 0x7FFFFFFF;
constexpr size_t kMaxEntries = 65535;
constexpr uint16_t kVersion = 20, kZip64Version = 45;
constexpr uint32_t kIn64 = 0xFFFFFFFF;  // the real value is in the zip64 field

class Record {
public:
    Record& u16(uint64_t value) { return little_endian(value, 2); }
    Record& u32(uint64_t value) { return little_endian(value, 4); }
    Record& u64(uint64_t value) { return little_endian(value, 8); }
    Record& text(std::string_view value) {
        bytes_ += value;
        return *this;
    }
    const std::string& bytes() const { return bytes_; }

private:
    Record& little_endian(uint64_t value, int size) {
        for (int i = 0; i < size; ++i) bytes_ += static_cast<char>(value >> (8 * i));
        return *this;
    }
    std::string bytes_;
};

struct Member {
    std::string name;
    uint32_t dos_time = 0x00210000;  // 1980-01-01 00:00:00, the date in the upper half
    uint32_t mode = 0600;
    uint64_t size = 0, packed = 0, offset = 0;
    uint32_t crc = 0;
    uint16_t method = MZ_DEFLATED;
    bool zip64 = false;

    uint16_t name_flag() const {
        return std::any_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) > 127; }) ? 0x800 : 0;
    }

    std::string local_header() const {
        Record record;
        record.u32(0x04034b50).u16(zip64 ? kZip64Version : kVersion).u16(name_flag()).u16(method).u32(dos_time).u32(crc);
        record.u32(zip64 ? kIn64 : packed).u32(zip64 ? kIn64 : size).u16(name.size()).u16(zip64 ? 20 : 0).text(name);
        if (zip64) record.u16(1).u16(16).u64(size).u64(packed);
        return record.bytes();
    }

    std::string directory_entry() const {
        const bool sizes64 = size > kZip64Limit || packed > kZip64Limit, offset64 = offset > kZip64Limit;
        const int extra = (sizes64 ? 16 : 0) + (offset64 ? 8 : 0);
        const uint16_t version = extra || zip64 ? kZip64Version : kVersion;
        constexpr uint16_t kSystem = os::kIsWindows ? 0 : 3;  // as Python: FAT or Unix
        Record record;
        record.u32(0x02014b50).u16(version | kSystem << 8).u16(version).u16(name_flag()).u16(method).u32(dos_time).u32(crc);
        record.u32(sizes64 ? kIn64 : packed).u32(sizes64 ? kIn64 : size).u16(name.size()).u16(extra ? extra + 4 : 0);
        record.u16(0).u16(0).u16(0).u32(mode << 16).u32(offset64 ? kIn64 : offset).text(name);
        if (extra) record.u16(1).u16(static_cast<uint64_t>(extra));
        if (sizes64) record.u64(size).u64(packed);
        if (offset64) record.u64(offset);
        return record.bytes();
    }
};

// Videos are compressed already: packing them again takes seconds and saves next to nothing
bool is_video(std::string_view name) {
    const std::string_view suffix = name.substr(std::min(name.rfind('.'), name.size()));
    return suffix == ".avi" || suffix == ".mp4";
}

uint32_t dos_time(std::time_t when) {
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &when);
#else
    localtime_r(&when, &local);
#endif
    const int year = local.tm_year + 1900;  // the format holds 1980 to 2107
    if (year < 1980) return Member().dos_time;
    const int date = (std::min(year, 2107) - 1980) << 9 | (local.tm_mon + 1) << 5 | local.tm_mday;
    const int time = local.tm_hour << 11 | local.tm_min << 5 | local.tm_sec / 2;
    return static_cast<uint32_t>(date) << 16 | static_cast<uint32_t>(time);
}

}  // namespace

struct Writer::Impl {
    File file;
    std::vector<Member> members;
    mz_stream stream{};
    std::unique_ptr<char[]> in{new char[kBlock]}, out{new char[kBlock]};

    Impl() {
        if (mz_deflateInit2(&stream, 6, MZ_DEFLATED, -MZ_DEFAULT_WINDOW_BITS, 9, MZ_DEFAULT_STRATEGY) != MZ_OK) throw std::bad_alloc();
    }
    ~Impl() { mz_deflateEnd(&stream); }

    void write(std::string_view data) {
        if (std::fwrite(data.data(), 1, data.size(), file.get()) != data.size()) throw Error("Cannot write the ZIP archive");
    }
    uint64_t position() {
        const int64_t at = tell(file.get());
        if (at < 0) throw Error("Cannot write the ZIP archive");
        return static_cast<uint64_t>(at);
    }

    void pack(Member& member, std::string_view data, bool last) {
        member.crc = static_cast<uint32_t>(mz_crc32(member.crc, reinterpret_cast<const unsigned char*>(data.data()), data.size()));
        if (member.method == MZ_DEFLATED) return deflate(member, data.data(), data.size(), last);
        write(data);
        member.packed += data.size();
    }

    void deflate(Member& member, const char* data, size_t size, bool last) {
        stream.next_in = reinterpret_cast<const unsigned char*>(data);
        stream.avail_in = static_cast<unsigned>(size);
        int status = MZ_OK;
        do {
            stream.next_out = reinterpret_cast<unsigned char*>(out.get());
            stream.avail_out = static_cast<unsigned>(kBlock);
            status = mz_deflate(&stream, last ? MZ_FINISH : MZ_NO_FLUSH);
            if (status != MZ_OK && status != MZ_STREAM_END && status != MZ_BUF_ERROR) throw Error("Cannot compress " + member.name);
            const size_t count = kBlock - stream.avail_out;
            write({out.get(), count});
            member.packed += count;
        } while (last ? status != MZ_STREAM_END : stream.avail_in > 0 || stream.avail_out == 0);
    }

    // The sizes are filled in afterwards, as they are only known then
    template <class Next>  // std::string_view next(): the next piece, empty at the end
    void add(Member member, Next next) {
        if (member.name.size() > 0xFFFF) throw Error("A name is too long for a ZIP archive");
        member.offset = position();
        if (is_video(member.name)) member.method = 0;
        member.zip64 = static_cast<double>(member.size) * 1.05 > static_cast<double>(kZip64Limit);
        write(member.local_header());
        mz_deflateReset(&stream);
        uint64_t left = member.size;
        for (std::string_view piece = next(); !piece.empty(); piece = next()) {
            if (piece.size() > left) throw Error(member.name + " grew while it was packed");
            left -= piece.size();
            pack(member, piece, false);
        }
        if (left > 0) throw Error(member.name + " is shorter than expected");
        pack(member, "", true);
        const uint64_t end = position();
        if (!seek(file.get(), member.offset)) throw Error("Cannot write the ZIP archive");
        write(member.local_header());
        if (!seek(file.get(), end)) throw Error("Cannot write the ZIP archive");
        members.push_back(std::move(member));
    }
};

Writer::Writer(const paths::fs::path& file) : impl_(std::make_unique<Impl>()) {
    impl_->file = open_file(file, "wb");
    if (!impl_->file) throw Error("Cannot create the ZIP archive " + paths::to_utf8(file));
}

Writer::~Writer() = default;

void Writer::add(std::string_view name, std::string_view data) {
    Member member;
    member.name = name;
    member.size = data.size();
    impl_->add(std::move(member), [&] {
        const std::string_view piece = data.substr(0, 256 * kBlock);  // miniz counts in 32 bits
        data.remove_prefix(piece.size());
        return piece;
    });
}

void Writer::add(std::string_view name, uint64_t size, const std::function<size_t(char* buffer, size_t capacity)>& read) {
    Member member;
    member.name = name;
    member.size = size;
    impl_->add(std::move(member), [&] { return std::string_view(impl_->in.get(), read(impl_->in.get(), kBlock)); });
}

void Writer::add_file(std::string_view name, const paths::fs::path& source) {
    const File file = open_file(source, "rb");
#ifdef _WIN32
    struct _stat64 info {};
    const bool found = file && _wstat64(source.c_str(), &info) == 0;
#else
    struct stat info {};
    const bool found = file && fstat(fileno(file.get()), &info) == 0;
#endif
    if (!found) throw Error("Cannot read " + paths::to_utf8(source));
    Member member;
    member.name = name;
    member.size = static_cast<uint64_t>(info.st_size);
    member.mode = info.st_mode & 0xFFFF;
    member.dos_time = dos_time(info.st_mtime);
    impl_->add(std::move(member), [&] {
        const size_t count = std::fread(impl_->in.get(), 1, kBlock, file.get());
        if (count == 0 && std::ferror(file.get())) throw Error("Cannot read " + paths::to_utf8(source));
        return std::string_view(impl_->in.get(), count);
    });
}

void Writer::finish() {
    const uint64_t start = impl_->position();
    for (const Member& member : impl_->members) impl_->write(member.directory_entry());
    const uint64_t count = impl_->members.size(), end = impl_->position(), size = end - start;
    Record record;
    if (count > kMaxEntries || start > kZip64Limit || size > kZip64Limit) {
        record.u32(0x06064b50).u64(44).u16(kZip64Version).u16(kZip64Version).u32(0).u32(0).u64(count).u64(count).u64(size).u64(start);
        record.u32(0x07064b50).u32(0).u64(end).u32(1);
    }
    record.u32(0x06054b50).u16(0).u16(0).u16(std::min<uint64_t>(count, 0xFFFF)).u16(std::min<uint64_t>(count, 0xFFFF));
    record.u32(std::min<uint64_t>(size, kIn64)).u32(std::min<uint64_t>(start, kIn64)).u16(0);
    impl_->write(record.bytes());
    if (std::fclose(impl_->file.release()) != 0) throw Error("Cannot write the ZIP archive");
}

}  // namespace etvr::zip
