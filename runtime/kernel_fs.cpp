// Xbox file system -> PC files.
//   d:\  game:\  \Device\Cdrom0\   -> the extracted game folder (read-only)
//   any other device (cache:, e:, ...) -> runtime\build\xbox_storage\<device>\ (writable)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>
#include <unordered_map>
#include <atomic>
#include "runtime.h"

namespace fs = std::filesystem;
#define IMPL(name) PPC_FUNC(__imp__##name)
#define ENTER(name) g_lastImport = #name; LogImport(#name, ctx, true)

enum : uint32_t {
    S_OK_ = 0, S_NOT_FOUND = 0xC0000034, S_PATH_NOT_FOUND = 0xC000003A, S_EOF = 0xC0000011,
    S_NO_MORE_FILES = 0x80000006, S_BAD_HANDLE = 0xC0000008, S_COLLISION = 0xC0000035,
    S_NOT_IMPL = 0xC0000002, S_LENGTH = 0xC0000004
};

struct XFile
{
    std::string guestPath;
    fs::path hostPath;
    bool dir = false;
    HANDLE h = INVALID_HANDLE_VALUE;
    uint64_t pos = 0;
    std::vector<fs::directory_entry> listing; size_t listIndex = 0; bool listed = false;
    uint32_t reads = 0; uint64_t bytesRead = 0;
};
extern std::atomic<bool> g_traceSync;
bool g_skipVideos = false;
static std::mutex g_fsMutex;
static std::unordered_map<uint32_t, XFile*> g_files;

static XFile* GetFile(uint32_t h) { std::lock_guard<std::mutex> lk(g_fsMutex); auto it = g_files.find(h); return it == g_files.end() ? nullptr : it->second; }
bool CloseIfFile(uint32_t h)
{
    XFile* f = nullptr;
    { std::lock_guard<std::mutex> lk(g_fsMutex); auto it = g_files.find(h); if (it == g_files.end()) return false; f = it->second; g_files.erase(it); }
    if (f->h != INVALID_HANDLE_VALUE) CloseHandle(f->h);
    if (f->reads) Log("   closed \"%s\": %u reads, %llu bytes\n", f->guestPath.c_str(), f->reads, (unsigned long long)f->bytesRead);
    delete f; return true;
}

static std::string Lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }
static const fs::path& GameDir() { static fs::path p = fs::path(SR_GAME_DIR); return p; }
static const fs::path& StorageDir() { static fs::path p = fs::current_path() / "xbox_storage"; return p; }

// Turns an Xbox path into a PC path. writable = whether it maps to the writable storage area.
static fs::path MapPath(std::string p, bool& writable)
{
    writable = false;
    std::string l = Lower(p);
    auto strip = [&](size_t n) { p = p.substr(n); l = l.substr(n); };
    if (l.rfind("\\??\\", 0) == 0) strip(4);
    if (l.rfind("\\device\\cdrom0", 0) == 0) strip(14), p = "d:" + p, l = "d:" + l;
    if (l.rfind("\\device\\harddisk0\\partition1", 0) == 0) strip(28), p = "hdd:" + p, l = "hdd:" + l;
    std::string device, rest = p;
    size_t colon = l.find(':');
    if (colon != std::string::npos && colon < 16) { device = l.substr(0, colon); rest = p.substr(colon + 1); }
    while (!rest.empty() && (rest[0] == '\\' || rest[0] == '/')) rest.erase(0, 1);
    for (auto& c : rest) if (c == '\\') c = '/';
    while (!rest.empty() && rest.back() == '/') rest.pop_back();
    fs::path root;
    if (device.empty() || device == "d" || device == "game" || device == "dvd" || device == "cdrom0") root = GameDir();
    else { writable = true; root = StorageDir() / device; }
    return rest.empty() ? root : root / fs::path(rest);
}

static std::string ReadAnsi(uint32_t s) { if (!s) return ""; uint16_t n = LD16(s); uint32_t b = LD32(s + 4); return b ? std::string((const char*)GPtr(b), n) : ""; }

static uint64_t FileTimeOf(const fs::path& p)
{
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return 0;
    return ((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
}
static uint64_t SizeOf(XFile* f)
{
    if (f->dir) return 0;
    LARGE_INTEGER s{}; GetFileSizeEx(f->h, &s); return (uint64_t)s.QuadPart;
}
static void SetIosb(uint32_t iosb, uint32_t status, uint32_t info) { if (iosb) { ST32(iosb, status); ST32(iosb + 4, info); } }

// Shared by NtCreateFile/NtOpenFile. disposition: 0 supersede,1 open,2 create,3 open_if,4 overwrite,5 overwrite_if
static uint32_t OpenCommon(PPCContext& ctx, uint32_t handleOut, uint32_t access, uint32_t objAttr, uint32_t iosb, uint32_t disposition)
{
    std::string name = ReadAnsi(objAttr ? LD32(objAttr + 4) : 0);
    uint32_t rootHandle = objAttr ? LD32(objAttr) : 0;
    bool writable; fs::path host;
    if (XFile* root = rootHandle ? GetFile(rootHandle) : nullptr)
    {
        std::string rest = name; for (auto& c : rest) if (c == '\\') c = '/';
        while (!rest.empty() && rest[0] == '/') rest.erase(0, 1);
        host = rest.empty() ? root->hostPath : root->hostPath / fs::path(rest);
        writable = host.string().rfind(StorageDir().string(), 0) == 0;
        name = root->guestPath + "\\" + name;
    }
    else host = MapPath(name, writable);

    std::error_code ec;
    if (g_skipVideos && Lower(name).find(".bik") != std::string::npos)
    {
        Log("   open \"%s\" -> hidden (skip-videos mode)\n", name.c_str());
        SetIosb(iosb, S_NOT_FOUND, 0); return S_NOT_FOUND;
    }
    bool exists = fs::exists(host, ec), isDir = exists && fs::is_directory(host, ec);
    bool wantsCreate = disposition != 1;
    uint32_t created = 1; // FILE_OPENED

    if (!exists)
    {
        if (!wantsCreate || !writable)
        {
            Log("   open \"%s\" -> not found\n", name.c_str());
            SetIosb(iosb, S_NOT_FOUND, 0); return fs::exists(host.parent_path(), ec) ? S_NOT_FOUND : S_PATH_NOT_FOUND;
        }
        fs::create_directories(host.parent_path(), ec);
        created = 2; // FILE_CREATED
    }
    else if (disposition == 2) { SetIosb(iosb, S_COLLISION, 0); return S_COLLISION; }

    auto* f = new XFile; f->guestPath = name; f->hostPath = host; f->dir = isDir;
    if (!isDir)
    {
        bool wantWrite = writable && (access & 0x40000006);   // GENERIC_WRITE / FILE_WRITE_DATA / FILE_APPEND_DATA
        DWORD disp = OPEN_EXISTING;
        if (writable) disp = (disposition == 0 || disposition == 5) ? CREATE_ALWAYS : disposition == 4 ? TRUNCATE_EXISTING : (disposition == 2 || disposition == 3) ? OPEN_ALWAYS : OPEN_EXISTING;
        f->h = CreateFileW(host.c_str(), GENERIC_READ | (wantWrite ? GENERIC_WRITE : 0), FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f->h == INVALID_HANDLE_VALUE)
        {
            Log("   open \"%s\" -> Windows error %lu\n", name.c_str(), GetLastError());
            delete f; SetIosb(iosb, S_NOT_FOUND, 0); return S_NOT_FOUND;
        }
    }
    uint32_t h = NewHandle();
    { std::lock_guard<std::mutex> lk(g_fsMutex); g_files[h] = f; }
    ST32(handleOut, h);
    SetIosb(iosb, S_OK_, created);
    Log("   open \"%s\" -> %s%s\n", name.c_str(), isDir ? "folder " : "", host.string().c_str());
    if (name.find(".bik") != std::string::npos && !g_traceSync) { g_traceSync = true; Log("   (sync trace on from here)\n"); }
    return S_OK_;
}

IMPL(NtOpenFile)   // (u32* handle, access, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, share, options)
{
    ENTER(NtOpenFile);
    RET(OpenCommon(ctx, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, 1));
}
IMPL(NtCreateFile) // (u32* handle, access, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, alloc*, attrs, share, disposition, options)
{
    ENTER(NtCreateFile);
    RET(OpenCommon(ctx, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r10.u32));
}

IMPL(NtReadFile)   // (handle, event, apc, apcCtx, iosb, buffer, length, i64* offset)
{
    ENTER(NtReadFile);
    XFile* f = GetFile(ctx.r3.u32);
    if (!f || f->dir) RET(S_BAD_HANDLE);
    uint32_t iosb = ctx.r7.u32, buf = ctx.r8.u32, len = ctx.r9.u32;
    uint64_t off = ctx.r10.u32 ? LD64(ctx.r10.u32) : f->pos;
    if (ctx.r10.u32 && off == 0xFFFFFFFFFFFFFFFEull) off = f->pos;   // FILE_USE_FILE_POINTER_POSITION
    OVERLAPPED ov{}; ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    EnsureCommitted(buf, len);
    BOOL ok = ReadFile(f->h, GPtr(buf), len, &got, &ov);
    if (!ok && GetLastError() != ERROR_HANDLE_EOF)
    {
        static std::atomic<int> shown{0};
        if (shown++ < 10) Log("!! read of \"%s\" failed: Windows error %lu (buffer 0x%08X, %u bytes)\n", f->guestPath.c_str(), GetLastError(), buf, len);
    }
    f->pos = off + got;
    if (!ok && GetLastError() != ERROR_HANDLE_EOF) { SetIosb(iosb, S_EOF, 0); RET(S_EOF); }
    if (got == 0 && len != 0) { SetIosb(iosb, S_EOF, 0); RET(S_EOF); }
    SetIosb(iosb, S_OK_, got);
    f->reads++;
    f->bytesRead += got;
    if (f->guestPath.find(".bik") != std::string::npos && (f->reads <= 40 || f->reads % 100 == 0))
        Log("   video read #%u from \"%s\": %u bytes at offset %llu\n", f->reads, f->guestPath.c_str(), got, (unsigned long long)off);
    if (ctx.r4.u32) SignalEventHandle(ctx.r4.u32);   // async-style read: signal its event
    if (ctx.r5.u32)
    {
        static std::atomic<int> shown{0};
        if (shown++ < 5) Log("   async read of \"%s\" with completion routine 0x%08X\n", f->guestPath.c_str(), ctx.r5.u32);
        QueueApc(ctx.r5.u32, ctx.r6.u32, iosb, 0);
    }
    RET(S_OK_);
}
IMPL(NtWriteFile)
{
    ENTER(NtWriteFile);
    XFile* f = GetFile(ctx.r3.u32);
    if (!f || f->dir) RET(S_BAD_HANDLE);
    uint32_t iosb = ctx.r7.u32, buf = ctx.r8.u32, len = ctx.r9.u32;
    uint64_t off = ctx.r10.u32 ? LD64(ctx.r10.u32) : f->pos;
    if (ctx.r10.u32 && off == 0xFFFFFFFFFFFFFFFEull) off = f->pos;
    OVERLAPPED ov{}; ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD put = 0;
    EnsureCommitted(buf, len);
    if (!WriteFile(f->h, GPtr(buf), len, &put, &ov)) { SetIosb(iosb, 0xC0000022, 0); RET(0xC0000022); }
    f->pos = off + put; SetIosb(iosb, S_OK_, put);
    if (ctx.r4.u32) SignalEventHandle(ctx.r4.u32);
    if (ctx.r5.u32) QueueApc(ctx.r5.u32, ctx.r6.u32, iosb, 0);
    RET(S_OK_);
}
IMPL(NtFlushBuffersFile) { ENTER(NtFlushBuffersFile); if (XFile* f = GetFile(ctx.r3.u32)) if (!f->dir) FlushFileBuffers(f->h); RET(S_OK_); }

IMPL(NtQueryInformationFile)  // (handle, iosb, info, length, class)
{
    ENTER(NtQueryInformationFile);
    XFile* f = GetFile(ctx.r3.u32);
    uint32_t iosb = ctx.r4.u32, p = ctx.r5.u32, cls = ctx.r7.u32;
    if (!f) RET(S_BAD_HANDLE);
    uint64_t size = SizeOf(f), t = FileTimeOf(f->hostPath);
    uint32_t attrs = f->dir ? 0x10 : 0x80;
    switch (cls)
    {
    case 4:  memset(GPtr(p), 0, 0x28); ST64(p, t); ST64(p + 8, t); ST64(p + 0x10, t); ST64(p + 0x18, t); ST32(p + 0x20, attrs); SetIosb(iosb, 0, 0x28); break;
    case 5:  memset(GPtr(p), 0, 0x18); ST64(p, (size + 0xFFF) & ~0xFFFull); ST64(p + 8, size); ST32(p + 0x10, 1); GPtr(p)[0x15] = f->dir; SetIosb(iosb, 0, 0x18); break;
    case 14: ST64(p, f->pos); SetIosb(iosb, 0, 8); break;
    case 20: ST64(p, size); SetIosb(iosb, 0, 8); break;
    case 34: memset(GPtr(p), 0, 0x38); for (int i = 0; i < 4; i++) ST64(p + i * 8, t);
             ST64(p + 0x20, (size + 0xFFF) & ~0xFFFull); ST64(p + 0x28, size); ST32(p + 0x30, attrs); SetIosb(iosb, 0, 0x38); break;
    default: Log("   NtQueryInformationFile: unhandled class %u\n", cls); SetIosb(iosb, S_NOT_IMPL, 0); RET(S_NOT_IMPL);
    }
    RET(S_OK_);
}
IMPL(NtSetInformationFile)    // (handle, iosb, info, length, class)
{
    ENTER(NtSetInformationFile);
    XFile* f = GetFile(ctx.r3.u32);
    uint32_t iosb = ctx.r4.u32, p = ctx.r5.u32, cls = ctx.r7.u32;
    if (!f) RET(S_BAD_HANDLE);
    if (cls == 14) f->pos = LD64(p);
    else if ((cls == 19 || cls == 20) && !f->dir) { LARGE_INTEGER li; li.QuadPart = (LONGLONG)LD64(p); SetFilePointerEx(f->h, li, nullptr, FILE_BEGIN); SetEndOfFile(f->h); }
    SetIosb(iosb, 0, 0); RET(S_OK_);
}
IMPL(NtQueryVolumeInformationFile)  // (handle, iosb, info, length, class)
{
    ENTER(NtQueryVolumeInformationFile);
    uint32_t iosb = ctx.r4.u32, p = ctx.r5.u32, cls = ctx.r7.u32;
    if (cls == 3) { ST64(p, 0x200000); ST64(p + 8, 0x100000); ST32(p + 0x10, 8); ST32(p + 0x14, 0x200); SetIosb(iosb, 0, 0x18); RET(S_OK_); }
    if (cls == 5) { ST32(p, 0); ST32(p + 4, 255); ST32(p + 8, 4); memcpy(GPtr(p + 0xC), "FATX", 4); SetIosb(iosb, 0, 0x10); RET(S_OK_); }
    if (cls == 1) { memset(GPtr(p), 0, 0x18); SetIosb(iosb, 0, 0x18); RET(S_OK_); }
    Log("   NtQueryVolumeInformationFile: unhandled class %u\n", cls);
    SetIosb(iosb, S_NOT_IMPL, 0); RET(S_NOT_IMPL);
}

static bool WildMatch(const char* pat, const char* s)
{
    if (!*pat) return !*s;
    if (*pat == '*') return WildMatch(pat + 1, s) || (*s && WildMatch(pat, s + 1));
    if (*s && (*pat == '?' || tolower((unsigned char)*pat) == tolower((unsigned char)*s))) return WildMatch(pat + 1, s + 1);
    return false;
}
IMPL(NtQueryDirectoryFile)   // (handle, event, apc, apcCtx, iosb, info, length, ANSI_STRING* mask, restartScan)
{
    ENTER(NtQueryDirectoryFile);
    XFile* f = GetFile(ctx.r3.u32);
    uint32_t iosb = ctx.r7.u32, p = ctx.r8.u32, len = ctx.r9.u32;
    if (!f || !f->dir) { SetIosb(iosb, S_BAD_HANDLE, 0); RET(S_BAD_HANDLE); }
    std::string mask = ReadAnsi(ctx.r10.u32); if (mask.empty()) mask = "*";
    if (!f->listed)
    {
        std::error_code ec;
        for (auto& e : fs::directory_iterator(f->hostPath, ec))
            if (WildMatch(mask.c_str(), e.path().filename().string().c_str())) f->listing.push_back(e);
        f->listed = true; f->listIndex = 0;
        Log("   list folder \"%s\" (%s): %zu entries\n", f->guestPath.c_str(), mask.c_str(), f->listing.size());
    }
    if (f->listIndex >= f->listing.size()) { SetIosb(iosb, S_NO_MORE_FILES, 0); RET(S_NO_MORE_FILES); }
    auto& e = f->listing[f->listIndex];
    std::string fn = e.path().filename().string();
    if (len < 0x40 + fn.size()) { SetIosb(iosb, S_LENGTH, 0); RET(S_LENGTH); }
    f->listIndex++;
    std::error_code ec;
    bool d = e.is_directory(ec); uint64_t sz = d ? 0 : e.file_size(ec); uint64_t t = FileTimeOf(e.path());
    memset(GPtr(p), 0, 0x40);
    ST32(p + 0x4, (uint32_t)f->listIndex);
    for (int i = 0; i < 4; i++) ST64(p + 0x8 + i * 8, t);
    ST64(p + 0x28, sz); ST64(p + 0x30, (sz + 0xFFF) & ~0xFFFull);
    ST32(p + 0x38, d ? 0x10 : 0x80); ST32(p + 0x3C, (uint32_t)fn.size());
    memcpy(GPtr(p + 0x40), fn.data(), fn.size());
    SetIosb(iosb, S_OK_, 0x40 + (uint32_t)fn.size());
    RET(S_OK_);
}

IMPL(NtClose) { ENTER(NtClose); CloseIfFile(ctx.r3.u32); RET(S_OK_); }

IMPL(RtlNtStatusToDosError)
{
    ENTER(RtlNtStatusToDosError);
    uint32_t s = ctx.r3.u32;
    RET(s == 0 ? 0 : s == S_NOT_FOUND ? 2 : s == S_PATH_NOT_FOUND ? 3 : s == S_EOF ? 38 : s == S_NO_MORE_FILES ? 18 :
        s == S_BAD_HANDLE ? 6 : s == S_COLLISION ? 183 : s == 0xC0000022 ? 5 : (s & 0xFFFF));
}
