#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "chmarchive.h"

#include <mspack.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <list>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

// Objects are decompressed and cached one window at a time, so a small read never costs more than a window (plus
// whatever libmspack needs to get to the nearest LZX reset point).
constexpr uint64_t WINDOW_SIZE {256 * 1024};
// Objects bigger than this are treated as nonexistent: callers size buffers from the (untrusted) length.
constexpr uint64_t MAX_OBJECT_SIZE {std::min<uint64_t>(1024 * 1024 * 1024, SIZE_MAX)};
// Upper bound for the decompressed data kept around. The most recently used chunk is always kept.
constexpr uint64_t CACHE_BUDGET {64 * 1024 * 1024};

constexpr uint64_t IO_BLOCK {1024 * 1024};

#ifdef _WIN32
inline int file_seek(FILE* fp, off_t offset, int whence)
{
    return _fseeki64(fp, offset, whence);
}
inline off_t file_tell(FILE* fp)
{
    return _ftelli64(fp);
}
#else
inline int file_seek(FILE* fp, off_t offset, int whence)
{
    return fseeko(fp, offset, whence);
}
inline off_t file_tell(FILE* fp)
{
    return ftello(fp);
}
#endif

// Receives the decompressed bytes of one window of an object.
struct Sink {
    explicit Sink(uint64_t l) : limit {l} { }

    uint64_t                   limit;
    std::vector<unsigned char> data;
};

// What libmspack sees as a file: either a real file opened for reading or the in-memory sink.
struct SysFile {
    FILE* fp {nullptr};
    Sink* sink {nullptr};
};

struct System : mspack_system {
    Sink* sink {nullptr};
};

mspack_file* sys_open(mspack_system* self, const char* filename, int mode)
{
    auto* sys = static_cast<System*>(self);
    auto* f   = new (std::nothrow) SysFile;

    if (!f)
        return nullptr;

    if (mode == MSPACK_SYS_OPEN_WRITE)
        f->sink = sys->sink;
    else if (mode == MSPACK_SYS_OPEN_READ && filename)
        f->fp = fopen(filename, "rb");

    if (!f->fp && !f->sink) {
        delete f;
        return nullptr;
    }

    return reinterpret_cast<mspack_file*>(f);
}

void sys_close(mspack_file* file)
{
    auto* f = reinterpret_cast<SysFile*>(file);

    if (f->fp)
        fclose(f->fp);

    delete f;
}

int sys_read(mspack_file* file, void* buffer, int bytes)
{
    auto* f = reinterpret_cast<SysFile*>(file);

    if (!f->fp || bytes < 0)
        return -1;

    auto n = fread(buffer, 1, static_cast<size_t>(bytes), f->fp);
    return (n == 0 && ferror(f->fp)) ? -1 : static_cast<int>(n);
}

int sys_write(mspack_file* file, void* buffer, int bytes)
{
    auto* f = reinterpret_cast<SysFile*>(file);

    if (!f->sink || bytes < 0)
        return -1;

    auto& sink = *f->sink;

    if (static_cast<uint64_t>(bytes) > sink.limit - sink.data.size())
        return -1;

    try {
        auto* const src = static_cast<const unsigned char*>(buffer);
        sink.data.insert(sink.data.end(), src, src + bytes);
    } catch (...) {
        return -1;
    }

    return bytes;
}

int sys_seek(mspack_file* file, off_t offset, int mode)
{
    auto* f = reinterpret_cast<SysFile*>(file);

    if (!f->fp)
        return -1;

    static constexpr int whence[] = {SEEK_SET, SEEK_CUR, SEEK_END}; // indexed by MSPACK_SYS_SEEK_*

    return mode >= 0 && mode < 3 ? file_seek(f->fp, offset, whence[mode]) : -1;
}

off_t sys_tell(mspack_file* file)
{
    auto* f = reinterpret_cast<SysFile*>(file);
    return f->fp ? file_tell(f->fp) : -1;
}

// libmspack insists on all callbacks being set; warnings are deliberately dropped, as CHMLIB did.
void sys_message(mspack_file*, const char*, ...)
{
}
void* sys_alloc(mspack_system*, size_t bytes)
{
    return malloc(bytes);
}
void sys_free(void* ptr)
{
    free(ptr);
}
void sys_copy(void* src, void* dest, size_t bytes)
{
    memcpy(dest, src, bytes);
}

std::string lowerCase(std::string result)
{
    for (auto& c : result)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');

    return result;
}

bool readEncint(const unsigned char*& p, const unsigned char* end, uint64_t& value)
{
    value = 0;

    while (p < end) {
        const auto byte = *p++;

        if (value >> 57)
            return false;

        value = (value << 7) | (byte & 0x7F);

        if (!(byte & 0x80))
            return true;
    }

    return false;
}

uint64_t nextArchiveId()
{
    static std::atomic<uint64_t> counter {0};
    return ++counter;
}

} // namespace

struct chmFile {
    ~chmFile()
    {
        if (raw)
            sys.close(raw);

        if (header)
            decompressor->close(decompressor, header);

        if (decompressor)
            mspack_destroy_chm_decompressor(decompressor);
    }

    chmFile()                          = default;
    chmFile(const chmFile&)            = delete;
    chmFile& operator=(const chmFile&) = delete;

    bool    Init(const char* filename);
    int64_t Read(const mschmd_file* file, uint64_t addr, unsigned char* buf, uint64_t len);

    const uint64_t id {nextArchiveId()}; // chmUnitInfo refers to its archive by this, not by address

    // Read-only once Init() is done. Keys are lower-cased paths.
    std::unordered_map<std::string, const mschmd_file*> files;

private:
    struct Entry {
        mschmd_file file {};
        std::string name;
    };

    bool ReadDirectory();
    void ParseDirectoryChunk(const unsigned char* chunk, size_t size);

    struct Chunk {
        const mschmd_file*         file;
        uint64_t                   start;
        std::vector<unsigned char> data;
    };

    int64_t ReadUncompressed(const mschmd_file* file, uint64_t addr, unsigned char* buf, uint64_t len);
    Chunk*  FindChunk(const mschmd_file* file, uint64_t pos);
    Chunk*  LoadChunk(const mschmd_file* file, uint64_t pos);

    std::string path; // libmspack keeps a pointer to it and reopens the file on every extract()
    System      sys {{sys_open, sys_close, sys_read, sys_write, sys_seek, sys_tell, sys_message, sys_alloc, sys_free,
                      sys_copy, nullptr},
                     nullptr}; // mspack_system's members in declaration order, then the sink
    mschm_decompressor* decompressor {nullptr};
    mschmd_header*      header {nullptr};
    mspack_file*        raw {nullptr};
    std::mutex          mutex;
    std::deque<Entry>   entries; // stable addresses: the cache and chmUnitInfo point into it
    std::list<Chunk>    cache;   // most recently used first
    uint64_t            cached {0};
};

bool chmFile::Init(const char* filename)
{
    int selftest = MSPACK_ERR_OK;
    MSPACK_SYS_SELFTEST(selftest);

    if (selftest != MSPACK_ERR_OK)
        return false;

    decompressor = mspack_create_chm_decompressor(&sys);

    if (!decompressor)
        return false;

    path   = filename;
    header = decompressor->open(decompressor, path.c_str());

    if (!header)
        return false;

    raw = sys.open(&sys, path.c_str(), MSPACK_SYS_OPEN_READ);

    if (!raw)
        return false;

    return ReadDirectory();
}

// libmspack trusts the entry count in each chunk's trailer, so one chunk with a wrong count (seen in the wild:
// ekitapV2.chm has a chunk that claims 0 entries and holds 222) silently drops files. CHMLIB reads up to the
// chunk's free space instead and accepts such files, so do the same here, with bounds checks.
bool chmFile::ReadDirectory()
{
    const auto size = static_cast<size_t>(header->chunk_size);

    // Older libmspack versions don't bound the chunk size, so do it here.
    if (header->dir_offset < 0 || size < 20 || size > 64 * 1024 || header->first_pmgl > header->last_pmgl
        || header->last_pmgl >= header->num_chunks)
        return false;

    if (sys.seek(raw, header->dir_offset + static_cast<off_t>(header->first_pmgl) * static_cast<off_t>(size),
                 MSPACK_SYS_SEEK_START)
        != 0)
        return false;

    std::vector<unsigned char> chunk(size);

    // In file order, so emplace() keeps the first of any names that differ only in case.
    for (auto n = header->first_pmgl; n <= header->last_pmgl; ++n) {
        if (sys.read(raw, chunk.data(), static_cast<int>(size)) != static_cast<int>(size))
            return false;

        if (memcmp(chunk.data(), "PMGL", 4) == 0)
            ParseDirectoryChunk(chunk.data(), size);
    }

    return true;
}

void chmFile::ParseDirectoryChunk(const unsigned char* chunk, size_t size)
{
    const auto free = static_cast<size_t>(chunk[4]) | static_cast<size_t>(chunk[5]) << 8
        | static_cast<size_t>(chunk[6]) << 16 | static_cast<size_t>(chunk[7]) << 24;

    if (free > size - 20)
        return;

    const auto* p   = chunk + 20;
    const auto* end = chunk + size - free;

    while (p < end) {
        uint64_t nameLen = 0, section = 0, offset = 0, length = 0;

        if (!readEncint(p, end, nameLen) || nameLen > static_cast<uint64_t>(end - p))
            return;

        const std::string_view name(reinterpret_cast<const char*>(p), nameLen);
        p += nameLen;

        if (!readEncint(p, end, section) || !readEncint(p, end, offset) || !readEncint(p, end, length))
            return;

        constexpr auto maxOff = static_cast<uint64_t>(std::numeric_limits<off_t>::max());

        // Same filtering as libmspack: no blank names, empty directory entries, system files or bogus sections.
        if (name.size() < 2 || !name[0] || !name[1] || section > 1 || offset > maxOff || length > MAX_OBJECT_SIZE
            || (offset == 0 && length == 0 && name.back() == '/') || name.substr(0, 2) == "::")
            continue;

        auto key = lowerCase(std::string(name));

        if (files.count(key))
            continue;

        auto& e         = entries.emplace_back();
        e.name          = name;
        e.file.section  = section == 0 ? &header->sec0.base : &header->sec1.base;
        e.file.offset   = static_cast<off_t>(offset);
        e.file.length   = static_cast<off_t>(length);
        e.file.filename = const_cast<char*>(e.name.c_str());

        files.emplace(std::move(key), &e.file);
    }
}

int64_t chmFile::Read(const mschmd_file* file, uint64_t addr, unsigned char* buf, uint64_t len)
{
    std::lock_guard<std::mutex> lock(mutex);

    if (file->section == &header->sec0.base)
        return ReadUncompressed(file, addr, buf, len);

    uint64_t done = 0;

    while (done < len) {
        const auto pos   = addr + done;
        auto*      chunk = FindChunk(file, pos);

        if (!chunk)
            chunk = LoadChunk(file, pos);

        if (!chunk)
            break;

        const auto offset = pos - chunk->start;
        const auto count  = std::min<uint64_t>(len - done, chunk->data.size() - offset);

        memcpy(buf + done, chunk->data.data() + offset, count);
        done += count;
    }

    return static_cast<int64_t>(done);
}

int64_t chmFile::ReadUncompressed(const mschmd_file* file, uint64_t addr, unsigned char* buf, uint64_t len)
{
    if (header->sec0.offset < 0 || file->offset < 0)
        return 0;

    const auto base = static_cast<uint64_t>(header->sec0.offset) + static_cast<uint64_t>(file->offset);

    if (addr > UINT64_MAX - base)
        return 0;

    if (sys.seek(raw, static_cast<off_t>(base + addr), MSPACK_SYS_SEEK_START) != 0)
        return 0;

    uint64_t done = 0;

    while (done < len) {
        const auto want = static_cast<int>(std::min(len - done, IO_BLOCK));
        const auto got  = sys.read(raw, buf + done, want);

        if (got <= 0)
            break;

        done += static_cast<uint64_t>(got);
    }

    return static_cast<int64_t>(done);
}

chmFile::Chunk* chmFile::FindChunk(const mschmd_file* file, uint64_t pos)
{
    for (auto it = cache.begin(); it != cache.end(); ++it) {
        if (it->file == file && pos >= it->start && pos - it->start < it->data.size()) {
            cache.splice(cache.begin(), cache, it);
            return &cache.front();
        }
    }

    return nullptr;
}

chmFile::Chunk* chmFile::LoadChunk(const mschmd_file* file, uint64_t pos)
{
    const auto length = static_cast<uint64_t>(file->length);

    if (pos >= length)
        return nullptr;

    const auto start = pos - pos % WINDOW_SIZE;
    const auto end   = std::min(length, start + WINDOW_SIZE);

    if (static_cast<uint64_t>(file->offset) > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) - start)
        return nullptr;

    Sink sink(end - start);

    try {
        sink.data.reserve(end - start);
    } catch (...) {
        return nullptr;
    }

    // Ask libmspack for just this window. It starts from the nearest LZX reset point and keeps its decoder state,
    // so reading an object window after window doesn't decode anything twice.
    auto window   = *file;
    window.offset = file->offset + static_cast<off_t>(start);
    window.length = static_cast<off_t>(end - start);

    sys.sink       = &sink;
    const auto err = decompressor->extract(decompressor, &window, "");
    sys.sink       = nullptr;

    if (err != MSPACK_ERR_OK || sink.data.size() != end - start)
        return nullptr;

    try {
        cache.push_front(Chunk {file, start, std::move(sink.data)});
    } catch (...) {
        return nullptr;
    }

    cached += cache.front().data.size();

    while (cached > CACHE_BUDGET && cache.size() > 1) {
        cached -= cache.back().data.size();
        cache.pop_back();
    }

    return &cache.front();
}

chmFile* chm_open(const char* filename)
{
    if (!filename)
        return nullptr;

    try {
        auto* h = new chmFile;

        if (!h->Init(filename)) {
            delete h;
            return nullptr;
        }

        return h;
    } catch (...) {
        return nullptr;
    }
}

void chm_close(chmFile* h)
{
    delete h;
}

int chm_resolve_object(chmFile* h, const char* objPath, chmUnitInfo* ui)
{
    if (!h || !objPath || !ui)
        return CHM_RESOLVE_FAILURE;

    try {
        auto it = h->files.find(lowerCase(std::string(objPath)));

        if (it == h->files.end())
            return CHM_RESOLVE_FAILURE;

        ui->length  = static_cast<uint64_t>(it->second->length);
        ui->archive = h->id;
        ui->file    = it->second;
    } catch (...) {
        return CHM_RESOLVE_FAILURE;
    }

    return CHM_RESOLVE_SUCCESS;
}

int64_t chm_retrieve_object(chmFile* h, chmUnitInfo* ui, unsigned char* buf, uint64_t addr, int64_t len)
{
    if (!h || !ui || !buf || ui->archive != h->id || !ui->file || len <= 0)
        return 0;

    // Trust the archive's own record, not the caller's copy of the length.
    const auto length = static_cast<uint64_t>(ui->file->length);

    if (addr >= length)
        return 0;

    const auto count = std::min(static_cast<uint64_t>(len), length - addr);

    try {
        return h->Read(ui->file, addr, buf, count);
    } catch (...) {
        return 0;
    }
}
