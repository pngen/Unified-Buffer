#include "unified_buffer/backends/file_backend.hpp"
#include "unified_buffer/core/checked_math.hpp"
#include <cstring>
#include <string>
#include <atomic>
#if defined(_WIN32)
#include <windows.h>
#include <fileapi.h>
#elif defined(__linux__)
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace unified_buffer {

#if defined(_WIN32)
namespace {

std::wstring decode(const std::string& s, UINT code_page, DWORD flags) {
  const int n = MultiByteToWideChar(code_page, flags, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n > 0 ? static_cast<std::size_t>(n) : 0, L'\0');
  if (n > 0) MultiByteToWideChar(code_page, flags, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

std::string encode(const std::wstring& w, UINT code_page) {
  const int n = WideCharToMultiByte(code_page, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(n > 0 ? static_cast<std::size_t>(n) : 0, '\0');
  if (n > 0) WideCharToMultiByte(code_page, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}

// Paths are narrow strings in the interface (base directory, export handle).
// They are read as UTF-8, and as the system code page where they are not UTF-8.
std::wstring widen(const std::string& path) {
  std::wstring w = decode(path, CP_UTF8, MB_ERR_INVALID_CHARS);
  return w.empty() ? decode(path, CP_ACP, 0) : w;
}

// The system code page where it can hold the path, since that is what the narrow
// file functions of other programs take, and UTF-8 where it cannot.
std::string narrow(const std::wstring& path) {
  std::string s = encode(path, CP_ACP);
  return widen(s) == path ? s : encode(path, CP_UTF8);
}

}  // namespace
#endif

struct FileState {
  std::uint64_t size = 0;
  std::string path;
  // A file this domain created whose path was never handed out cannot be
  // reopened by anyone, so it is removed with the allocation.  Once the path
  // has been exported the file is left for whoever holds it.
  bool created = false;
  bool exported = false;
#if defined(_WIN32)
  HANDLE file = nullptr;
  HANDLE mapping = nullptr;
  void* view = nullptr;
  ~FileState() {
    if (view) UnmapViewOfFile(view);
    if (mapping) CloseHandle(mapping);
    if (file) CloseHandle(file);
    if (created && !exported) DeleteFileW(widen(path).c_str());
  }
#elif defined(__linux__)
  int fd = -1;
  void* view = nullptr;
  ~FileState() {
    if (view) munmap(view, size);
    if (fd >= 0) close(fd);
  }
#endif
};

FileBackedDomain::FileBackedDomain(std::uint64_t cap, const std::string& base_dir) : cap_(cap), base_dir_(base_dir) { init(); }

void FileBackedDomain::init() {
  if (base_dir_.empty()) {
#if defined(_WIN32)
    std::wstring tmp(GetTempPathW(0, nullptr), L'\0');
    const DWORD n = GetTempPathW(static_cast<DWORD>(tmp.size()), tmp.data());
    if (n > 0 && n < tmp.size()) { tmp.resize(n); base_dir_ = narrow(tmp); }
    else base_dir_ = ".";
#else
    const char* t = getenv("TMPDIR"); if (!t) t = "/tmp";
    base_dir_ = t;
#endif
  }
  caps_.set(Capability::HOST_READABLE);
  caps_.set(Capability::HOST_WRITABLE);
  caps_.set(Capability::CPU_MAPPABLE);
  caps_.set(Capability::EXPORTABLE);
  caps_.set(Capability::IMPORTABLE);
  caps_.set(Capability::PERSISTENT);
  caps_.set(Capability::SUPPORTS_EXPLICIT_FLUSH);
  caps_.set(Capability::SUPPORTS_EXPLICIT_INVALIDATE);
}

static std::uint64_t file_counter() { static std::atomic<std::uint64_t> c{0}; return c.fetch_add(1); }

#if defined(_WIN32)
Result<NativeAllocation> FileBackedDomain::allocate(std::uint64_t bytes, std::uint64_t alignment) {
  if (bytes == 0) return Error(ErrorCode::invalid_argument, "file alloc: zero size");
  // A mapped view starts on a 64 KiB boundary, so nothing stricter can be promised.
  if (alignment > 64 * 1024) return Error(ErrorCode::alignment_error, "file alloc: alignment too large");
  // The file names are a per-process sequence, so another runtime (or an
  // earlier run) may already own the next one.  An existing file is never
  // reused: it can be a buffer someone persisted or still has mapped.
  std::string path;
  HANDLE f = INVALID_HANDLE_VALUE;
  int denied = 0;
  for (;;) {
    path = base_dir_ + "\\ubf_" + std::to_string(file_counter()) + ".bin";
    f = CreateFileW(widen(path).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) break;
    const DWORD why = GetLastError();
    if (why == ERROR_FILE_EXISTS) continue;
    // A name whose file is just being deleted by another process is refused,
    // which looks the same as a directory without write permission.
    if ((why == ERROR_ACCESS_DENIED || why == ERROR_SHARING_VIOLATION) && ++denied < 16) continue;
    return Error(ErrorCode::backend_failure, "file alloc: CreateFile failed (error " + std::to_string(why) + ")");
  }
  LARGE_INTEGER sz; sz.QuadPart = static_cast<LONGLONG>(bytes);
  if (!SetFilePointerEx(f, sz, nullptr, FILE_BEGIN)) { CloseHandle(f); DeleteFileW(widen(path).c_str()); return Error(ErrorCode::backend_failure, "file alloc: seek failed"); }
  if (!SetEndOfFile(f)) { CloseHandle(f); DeleteFileW(widen(path).c_str()); return Error(ErrorCode::out_of_capacity, "file alloc: truncate failed"); }
  HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READWRITE, 0, 0, nullptr);
  if (!m) { CloseHandle(f); DeleteFileW(widen(path).c_str()); return Error(ErrorCode::mapping_failure, "file alloc: CreateFileMapping failed"); }
  void* view = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
  if (!view) { CloseHandle(m); CloseHandle(f); DeleteFileW(widen(path).c_str()); return Error(ErrorCode::mapping_failure, "file alloc: MapViewOfFile failed"); }
  auto st = std::make_shared<FileState>();
  st->file = f; st->mapping = m; st->view = view; st->size = bytes; st->path = path; st->created = true;
  NativeAllocation a;
  a.pointer = view; a.host_map = view; a.size = bytes; a.committed = bytes;
  a.alignment = alignment ? alignment : 64;
  a.domain = MemoryDomain::MMAP_STORAGE; a.backend = BackendId::FILE_BACKED;
  a.device = DeviceId{BackendId::FILE_BACKED, -1};
  a.state = st;
  return ok(std::move(a));
}

Result<std::uint64_t> FileBackedDomain::free(NativeAllocation& a) {
  if (!a.pointer) return Error(ErrorCode::invalid_argument, "file free: null");
  const auto bytes = a.committed;
  // An adopted view has no state of ours: the view itself is what is released.
  if (!a.state && !UnmapViewOfFile(a.pointer)) return Error(ErrorCode::mapping_failure, "file free: not a mapped view");
  a.state.reset();
  a = NativeAllocation{};
  return ok(bytes);
}

Result<std::string> FileBackedDomain::export_handle(const NativeAllocation& a) const {
  auto st = std::static_pointer_cast<FileState>(a.state);
  if (!st) return Error(ErrorCode::state_invalid, "file export: no state");
  st->exported = true;
  return ok(st->path);
}

bool path_is_beneath(const std::string& base, const std::string& path) {
  if (base.empty() || path.rfind(base, 0) != 0) return false;
  // The prefix has to end at a directory boundary: "C:\data" is not a parent
  // of "C:\database\x.bin".
  const char last = base.back();
  if (last == '\\' || last == '/') return true;
  return path.size() > base.size() && (path[base.size()] == '\\' || path[base.size()] == '/');
}

Result<NativeAllocation> FileBackedDomain::import_handle(const std::string& path, std::uint64_t size, std::uint64_t alignment) const {
  if (path.empty()) return Error(ErrorCode::import_failure, "file import: empty path");
  if (path.size() > 1024) return Error(ErrorCode::import_failure, "file import: path too long");
  // Path traversal protection: must be within the configured base dir and not contain .. segments.
  if (path.find("\\..\\") != std::string::npos || path.find("..") != std::string::npos)
    return Error(ErrorCode::import_failure, "file import: traversal rejected");
  if (!path_is_beneath(base_dir_, path)) return Error(ErrorCode::import_failure, "file import: outside base dir");
  HANDLE f = CreateFileW(widen(path).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return Error(ErrorCode::import_failure, "file import: open failed");
  LARGE_INTEGER fs; if (!GetFileSizeEx(f, &fs)) { CloseHandle(f); return Error(ErrorCode::import_failure, "file import: stat failed"); }
  if (static_cast<std::uint64_t>(fs.QuadPart) < size) { CloseHandle(f); return Error(ErrorCode::import_failure, "file import: file too small"); }
  HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READWRITE, 0, 0, nullptr);
  if (!m) { CloseHandle(f); return Error(ErrorCode::mapping_failure, "file import: mapping failed"); }
  void* view = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, size);
  if (!view) { CloseHandle(m); CloseHandle(f); return Error(ErrorCode::mapping_failure, "file import: map view failed"); }
  auto st = std::make_shared<FileState>();
  st->file = f; st->mapping = m; st->view = view; st->size = size; st->path = path;
  NativeAllocation a;
  a.pointer = view; a.host_map = view; a.size = size; a.committed = size;
  a.alignment = alignment ? alignment : 64;
  a.domain = MemoryDomain::MMAP_STORAGE; a.backend = BackendId::FILE_BACKED; a.state = st;
  a.device = DeviceId{BackendId::FILE_BACKED, -1};
  return ok(std::move(a));
}
#else
Result<NativeAllocation> FileBackedDomain::allocate(std::uint64_t, std::uint64_t) {
  return Error(ErrorCode::unsupported_domain, "file-backend: POSIX backend not compiled on this host");
}
Result<std::uint64_t> FileBackedDomain::free(NativeAllocation& a) { const auto bytes = a.committed; a = NativeAllocation{}; return ok(bytes); }
Result<std::string> FileBackedDomain::export_handle(const NativeAllocation&) const { return Error(ErrorCode::unsupported_capability, "file export: unsupported"); }
Result<NativeAllocation> FileBackedDomain::import_handle(const std::string&, std::uint64_t, std::uint64_t) const { return Error(ErrorCode::unsupported_capability, "file import: unsupported"); }
#endif

Status FileBackedDomain::zero(NativeAllocation& a, std::uint64_t offset, std::uint64_t len) {
  if (offset > a.committed || len > a.committed - offset) return Error(ErrorCode::bounds_error, "file zero: oob");
  std::memset(static_cast<char*>(a.host_map) + offset, 0, static_cast<std::size_t>(len));
  return ok_status();
}
Status FileBackedDomain::synchronize(NativeAllocation&) { return ok_status(); }
Status FileBackedDomain::flush(NativeAllocation& a) {
#if defined(_WIN32)
  if (a.host_map && !FlushViewOfFile(a.host_map, 0)) return Error(ErrorCode::backend_failure, "file flush: FlushViewOfFile failed");
  auto st = std::static_pointer_cast<FileState>(a.state);
  if (st && st->file && !FlushFileBuffers(st->file)) return Error(ErrorCode::backend_failure, "file flush: FlushFileBuffers failed");
#endif
  return ok_status();
}
Status FileBackedDomain::verify(NativeAllocation& a, std::uint64_t offset, std::uint64_t len) {
  if (!a.pointer) return Error(ErrorCode::state_invalid, "file verify: no backing");
  if (offset > a.committed || len > a.committed - offset) return Error(ErrorCode::bounds_error, "file verify: oob");
  volatile unsigned char* p = static_cast<volatile unsigned char*>(a.host_map) + offset;
  (void)p[0];
  return ok_status();
}
Result<void*> FileBackedDomain::map(NativeAllocation& a, AccessMode) { return ok(a.host_map); }
Status FileBackedDomain::unmap(NativeAllocation&, void*) { return ok_status(); }
Status FileBackedDomain::copy_in_domain(NativeAllocation& dst, std::uint64_t dst_off, const NativeAllocation& src, std::uint64_t src_off, std::uint64_t len) {
  if (dst_off > dst.committed || len > dst.committed - dst_off) return Error(ErrorCode::bounds_error, "file copy: dst oob");
  if (src_off > src.committed || len > src.committed - src_off) return Error(ErrorCode::bounds_error, "file copy: src oob");
  std::memmove(static_cast<char*>(dst.host_map) + dst_off, static_cast<const char*>(src.host_map) + src_off, static_cast<std::size_t>(len));
  return ok_status();
}
Result<CapacityInfo> FileBackedDomain::capacity() const { CapacityInfo ci; ci.total_capacity = cap_; return ok(ci); }
Result<std::uint64_t> FileBackedDomain::preferred_alignment() const { return ok(std::uint64_t{4096}); }
Result<std::uint64_t> FileBackedDomain::default_alignment() const { return ok(std::uint64_t{64}); }

}  // namespace unified_buffer
