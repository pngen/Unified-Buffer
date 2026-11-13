// Regression tests for accounting, ownership and backend correctness.
#include "unified_buffer/runtime.hpp"
#include "unified_buffer/buffer.hpp"
#include "unified_buffer/export.hpp"
#include "unified_buffer/backends/file_backend.hpp"
#include "unified_buffer/backends/shared_memory_backend.hpp"
#include "test_framework.hpp"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <malloc.h>
#include <string>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#endif

using namespace unified_buffer;

namespace {

const std::uint64_t kKiB = 1024;

long long host_bytes(Runtime& rt) { auto s = rt.stats(); return s.ok() ? (long long)s.value().host_bytes : -1; }
long long shared_bytes(Runtime& rt) { auto s = rt.stats(); return s.ok() ? (long long)s.value().shared_host_bytes : -1; }

AllocationRequest host_request(std::uint64_t size, NamespaceId ns, bool pooled) {
  AllocationRequest req;
  req.ns = ns;
  req.size = size;
  req.domain = MemoryDomain::HOST;
  req.flags.pooled = pooled;
  req.flags.zero_on_alloc = false;
  return req;
}

// The domain cap bounds the domain across all namespaces.
void test_domain_cap_spans_namespaces() {
  RuntimeConfig cfg;
  cfg.host_cap = 1024 * kKiB;
  cfg.enable_pool = false;
  Runtime rt(cfg);
  NamespaceConfig other; other.name = "other";
  CHECK_TRUE(rt.create_namespace(other).ok());  // id 2
  auto a = rt.allocate(host_request(768 * kKiB, kDefaultNamespace, false));
  CHECK_TRUE(a.ok());
  // 768 KiB more would put the domain at 1.5 MiB against a 1 MiB cap.
  auto b = rt.allocate(host_request(768 * kKiB, 2, false));
  CHECK_FALSE(b.ok());
  if (!b.ok()) CHECK_TRUE(b.error() == ErrorCode::out_of_capacity);
  CHECK_EQ(host_bytes(rt), (long long)(768 * kKiB));
  if (a.ok()) a.value().release();
  auto c = rt.allocate(host_request(768 * kKiB, 2, false));
  CHECK_TRUE(c.ok());
}

// A pool hit must not leave the request's reservation behind.
void test_pool_reuse_keeps_no_reservation() {
  Runtime rt;
  NamespaceConfig q; q.name = "quota"; q.host_quota = 64 * kKiB;
  CHECK_TRUE(rt.create_namespace(q).ok());  // id 2
  int served = 0;
  for (int i = 0; i < 40; ++i) {
    auto r = rt.allocate(host_request(4 * kKiB, 2, true));
    if (!r.ok()) break;
    ++served;
    r.value().release();  // back to the pool
  }
  CHECK_EQ(served, 40);
  auto s = rt.stats();
  CHECK_TRUE(s.ok());
  if (s.ok()) CHECK_TRUE(s.value().pool_hits >= 39);
}

// Pooled memory taken by another namespace is charged to that namespace.
void test_pooled_commitment_follows_the_owner() {
  Runtime rt;
  NamespaceConfig a; a.name = "a"; a.host_quota = 8 * kKiB;
  NamespaceConfig b; b.name = "b";
  CHECK_TRUE(rt.create_namespace(a).ok());  // id 2
  CHECK_TRUE(rt.create_namespace(b).ok());  // id 3
  auto first = rt.allocate(host_request(4 * kKiB, 2, true));
  CHECK_TRUE(first.ok());
  if (first.ok()) first.value().release();          // pooled, committed to "a"
  auto second = rt.allocate(host_request(4 * kKiB, 3, true));
  CHECK_TRUE(second.ok());                          // pool hit by "b"
  if (second.ok()) second.value().release();        // pooled again, now "b"'s
  CHECK_TRUE(rt.pool_trim().ok());
  CHECK_EQ(host_bytes(rt), 0);
  // Nothing of "a" is held any more: its whole quota is available.
  auto full = rt.allocate(host_request(8 * kKiB, 2, false));
  CHECK_TRUE(full.ok());
}

void test_unknown_namespace_is_rejected() {
  Runtime rt;
  auto r = rt.allocate(host_request(4 * kKiB, 4242, false));
  CHECK_FALSE(r.ok());
  if (!r.ok()) CHECK_TRUE(r.error() == ErrorCode::not_found);
  CHECK_EQ(host_bytes(rt), 0);
}

void test_namespace_can_forbid_export() {
  Runtime rt;
  NamespaceConfig sealed; sealed.name = "sealed"; sealed.allow_export = false;
  CHECK_TRUE(rt.create_namespace(sealed).ok());  // id 2
  AllocationRequest req;
  req.ns = 2; req.size = 4 * kKiB; req.domain = MemoryDomain::SHARED_HOST; req.flags.exportable = true;
  auto r = rt.allocate(req);
  CHECK_TRUE(r.ok());
  if (!r.ok()) return;
  auto d = rt.export_buffer(r.value());
  CHECK_FALSE(d.ok());
  if (!d.ok()) CHECK_TRUE(d.error() == ErrorCode::permission_failure);
  // The default namespace still exports.
  req.ns = kDefaultNamespace;
  auto open = rt.allocate(req);
  CHECK_TRUE(open.ok());
  if (open.ok()) CHECK_TRUE(rt.export_buffer(open.value()).ok());
}

// Wrapped and imported memory is not charged, so releasing it must not
// subtract from the bytes of buffers that are still alive.
void test_external_and_imported_release_keeps_accounting() {
  Runtime rt;
  auto live = rt.allocate(host_request(64 * kKiB, kDefaultNamespace, false));
  CHECK_TRUE(live.ok());
  CHECK_EQ(host_bytes(rt), (long long)(64 * kKiB));
  ExternalMemoryDesc ext;
  ext.pointer = _aligned_malloc(64 * kKiB, 64);
  ext.size = 64 * kKiB;
  ext.domain = MemoryDomain::HOST;
  ext.ownership = ExternalOwnership::ADOPT;
  auto adopted = rt.wrap_external(ext);
  CHECK_TRUE(adopted.ok());
  if (adopted.ok()) adopted.value().release();  // the runtime frees the adopted block
  else _aligned_free(ext.pointer);
  CHECK_EQ(host_bytes(rt), (long long)(64 * kKiB));

  AllocationRequest sreq;
  sreq.size = 64 * kKiB; sreq.domain = MemoryDomain::SHARED_HOST; sreq.flags.exportable = true; sreq.flags.pooled = false;
  auto shared = rt.allocate(sreq);
  CHECK_TRUE(shared.ok());
  if (!shared.ok()) return;
  auto desc = rt.export_buffer(shared.value());
  CHECK_TRUE(desc.ok());
  if (!desc.ok()) return;
  auto imported = rt.import(desc.value());
  CHECK_TRUE(imported.ok());
  if (imported.ok()) imported.value().release();
  CHECK_EQ(shared_bytes(rt), (long long)(64 * kKiB));
}

// Borrowed memory is never freed, and a migrated buffer is runtime-owned.
void test_migrating_borrowed_memory() {
  Runtime rt;
  auto live = rt.allocate(host_request(64 * kKiB, kDefaultNamespace, false));
  CHECK_TRUE(live.ok());
  auto* mine = static_cast<unsigned char*>(_aligned_malloc(64 * kKiB, 64));
  for (std::uint64_t i = 0; i < 64 * kKiB; ++i) mine[i] = static_cast<unsigned char>(i * 7 + 1);
  ExternalMemoryDesc ext;
  ext.pointer = mine; ext.size = 64 * kKiB; ext.domain = MemoryDomain::HOST; ext.ownership = ExternalOwnership::BORROW;
  auto borrowed = rt.wrap_external(ext);
  CHECK_TRUE(borrowed.ok());
  if (!borrowed.ok()) { _aligned_free(mine); return; }
  auto moved = rt.migrate(borrowed.value(), MemoryDomain::SHARED_HOST);
  CHECK_TRUE(moved.ok());
  // The live host buffer is still accounted; the copy is charged to the target.
  CHECK_EQ(host_bytes(rt), (long long)(64 * kKiB));
  CHECK_EQ(shared_bytes(rt), (long long)(64 * kKiB));
  if (moved.ok()) {
    std::vector<unsigned char> out(64 * kKiB);
    CHECK_TRUE(moved.value().copy_to(out.data(), 0, out.size()).ok());
    CHECK_TRUE(out[0] == 1 && out[100] == static_cast<unsigned char>(100 * 7 + 1));
    moved.value().release();
  }
  borrowed.value().release();
  // The runtime allocated the migrated copy, so it frees it.
  CHECK_EQ(shared_bytes(rt), 0);
  CHECK_EQ(host_bytes(rt), (long long)(64 * kKiB));
  _aligned_free(mine);  // still the caller's to free
}

void test_handle_of_another_runtime_is_refused() {
  Runtime rt1, rt2;
  AllocationRequest req;
  req.size = 4 * kKiB; req.domain = MemoryDomain::SHARED_HOST; req.flags.exportable = true; req.flags.pooled = false;
  auto r = rt1.allocate(req);
  CHECK_TRUE(r.ok());
  if (!r.ok()) return;
  auto m = rt2.migrate(r.value(), MemoryDomain::HOST);
  CHECK_FALSE(m.ok());
  if (!m.ok()) CHECK_TRUE(m.error() == ErrorCode::invalid_argument);
  auto d = rt2.export_buffer(r.value());
  CHECK_FALSE(d.ok());
  // The owning runtime is unaffected.
  CHECK_TRUE(r.value().verify().ok());
  CHECK_EQ(shared_bytes(rt1), (long long)(4 * kKiB));
  CHECK_EQ(host_bytes(rt2), 0);
}

// Once a buffer has been exported its backing can be opened by name, so it is
// released with the buffer and never handed to another one through the pool.
void test_exported_backing_is_not_recycled() {
  Runtime rt;
  AllocationRequest req;
  req.size = 64 * kKiB; req.domain = MemoryDomain::SHARED_HOST;
  req.flags.exportable = true; req.flags.pooled = true; req.flags.zero_on_alloc = false;
  auto a = rt.allocate(req);
  CHECK_TRUE(a.ok());
  if (!a.ok()) return;
  auto desc = rt.export_buffer(a.value());
  CHECK_TRUE(desc.ok());
  if (!desc.ok()) return;
  a.value().release();
  auto s = rt.stats();
  CHECK_TRUE(s.ok());
  if (s.ok()) { CHECK_EQ((long long)s.value().pooled_bytes, 0); CHECK_EQ((long long)s.value().shared_host_bytes, 0); }
  // The buffer is gone: its descriptor opens nothing, neither now nor after
  // another buffer of the same shape has been allocated.
  auto stale = rt.import(desc.value());
  CHECK_FALSE(stale.ok());
  auto b = rt.allocate(req);
  CHECK_TRUE(b.ok());
  auto again = rt.import(desc.value());
  CHECK_FALSE(again.ok());
  // A buffer that was never exported is still pooled.
  if (b.ok()) b.value().release();
  auto s2 = rt.stats();
  CHECK_TRUE(s2.ok());
  if (s2.ok()) CHECK_EQ((long long)s2.value().pooled_bytes, (long long)(64 * kKiB));
}

#if defined(_WIN32)
std::filesystem::path scratch_dir(const char* tag) {
  auto dir = std::filesystem::temp_directory_path() /
             ("ub-regress-" + std::string(tag) + "-" + std::to_string(GetCurrentProcessId()));
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  return dir;
}

std::size_t file_count(const std::filesystem::path& dir) {
  std::size_t n = 0;
  for (auto it = std::filesystem::directory_iterator(dir); it != std::filesystem::directory_iterator(); ++it) ++n;
  return n;
}

// A new allocation never reuses an existing file, a file nobody was given the
// path of goes away with its allocation, and an exported one stays.
void test_file_backend_names_and_lifetime() {
  const auto dir = scratch_dir("files");
  FileBackedDomain dom(0, dir.string());
  auto first = dom.allocate(4096, 64);
  CHECK_TRUE(first.ok());
  if (!first.ok()) return;
  auto exported = dom.export_handle(first.value());
  CHECK_TRUE(exported.ok());
  if (!exported.ok()) return;
  const std::filesystem::path first_path = exported.value();
  // "ubf_<n>.bin": the next allocation would use <n+1>.
  const std::string stem = first_path.stem().string();
  const unsigned long long n = std::strtoull(stem.substr(stem.find('_') + 1).c_str(), nullptr, 10);
  const auto taken = dir / ("ubf_" + std::to_string(n + 1) + ".bin");
  { std::ofstream persisted(taken, std::ios::binary); persisted << "persisted by another runtime"; }

  auto second = dom.allocate(4096, 64);
  CHECK_TRUE(second.ok());
  if (second.ok()) std::memset(second.value().host_map, 0xEE, 4096);
  std::string kept;
  { std::ifstream in(taken, std::ios::binary); std::getline(in, kept); }
  CHECK_TRUE(kept == "persisted by another runtime");

  // Releasing: the exported file stays for its importers; a file whose path
  // was never handed out is removed with its allocation.
  if (second.ok()) dom.free(second.value());
  auto third = dom.allocate(4096, 64);
  CHECK_TRUE(third.ok());
  if (third.ok()) dom.free(third.value());
  dom.free(first.value());
  CHECK_TRUE(std::filesystem::exists(first_path));
  CHECK_EQ((long long)file_count(dir), 2);  // the exported file and the foreign one
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// A directory that merely shares the base directory's name prefix is outside it.
void test_file_import_stays_inside_the_base_directory() {
  const auto base = scratch_dir("base");
  auto sibling = base;
  sibling += "-sibling";
  std::error_code ec;
  std::filesystem::remove_all(sibling, ec);
  std::filesystem::create_directories(sibling);
  const auto outside = sibling / "outside.bin";
  { std::ofstream f(outside, std::ios::binary); f << std::string(4096, 'x'); }
  const auto inside = base / "inside.bin";
  { std::ofstream f(inside, std::ios::binary); f << std::string(4096, 'y'); }

  FileBackedDomain dom(0, base.string());
  auto bad = dom.import_handle(outside.string(), 4096, 64);
  CHECK_FALSE(bad.ok());
  if (bad.ok()) dom.free(bad.value());
  auto good = dom.import_handle(inside.string(), 4096, 64);
  CHECK_TRUE(good.ok());
  if (good.ok()) dom.free(good.value());
  std::filesystem::remove_all(base, ec);
  std::filesystem::remove_all(sibling, ec);
}

// The next two mapping names can be derived from the ones already handed out
// (the name is "<seed ^ counter>_<counter>").
bool split_name(const std::string& name, std::uint64_t& a, std::uint64_t& b) {
  const auto first = name.find('_');
  const auto second = name.find('_', first + 1);
  if (first == std::string::npos || second == std::string::npos) return false;
  a = std::strtoull(name.substr(first + 1, second - first - 1).c_str(), nullptr, 10);
  b = std::strtoull(name.substr(second + 1).c_str(), nullptr, 10);
  return true;
}

// A mapping name that is already in use must not be handed out again: the
// allocation would be a view of somebody else's memory.
void test_shared_allocation_never_aliases_an_existing_mapping() {
  SharedMemoryDomain dom(0);
  auto a1 = dom.allocate(4096, 64);
  auto a2 = dom.allocate(4096, 64);
  CHECK_TRUE(a1.ok() && a2.ok());
  if (!a1.ok() || !a2.ok()) return;
  std::uint64_t x1 = 0, y1 = 0, x2 = 0, y2 = 0;
  const bool parsed = split_name(dom.export_handle(a1.value()).value_or(""), x1, y1) &&
                      split_name(dom.export_handle(a2.value()).value_or(""), x2, y2);
  CHECK_TRUE(parsed);
  if (!parsed) return;
  // Each name consumes two consecutive counter values; which of the two is
  // mixed into the first field is fixed by the build, so it is read off the
  // two names in hand.
  std::string next;
  if ((x1 ^ (y1 - 1)) == (x2 ^ (y2 - 1))) {
    const std::uint64_t seed = x1 ^ (y1 - 1);
    next = "UnifiedBuffer_" + std::to_string(seed ^ (y2 + 1)) + "_" + std::to_string(y2 + 2);
  } else {
    const std::uint64_t seed = x1 ^ (y1 + 1);
    CHECK_TRUE((x2 ^ (y2 + 1)) == seed);
    next = "UnifiedBuffer_" + std::to_string(seed ^ (y2 + 3)) + "_" + std::to_string(y2 + 2);
  }
  // Somebody else already owns the name the next allocation would pick.
  HANDLE theirs = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 4096, next.c_str());
  CHECK_TRUE(theirs != nullptr);
  if (!theirs) return;
  auto* their_view = static_cast<unsigned char*>(MapViewOfFile(theirs, FILE_MAP_ALL_ACCESS, 0, 0, 4096));
  CHECK_TRUE(their_view != nullptr);
  if (their_view) std::memset(their_view, 0x11, 4096);

  auto a3 = dom.allocate(4096, 64);
  CHECK_TRUE(a3.ok());
  if (a3.ok() && their_view) {
    std::memset(a3.value().host_map, 0xEE, 4096);
    CHECK_TRUE(their_view[0] == 0x11 && their_view[4095] == 0x11);
    CHECK_TRUE(dom.export_handle(a3.value()).value_or("") != next);
    dom.free(a3.value());
  }
  if (their_view) UnmapViewOfFile(their_view);
  CloseHandle(theirs);
  dom.free(a2.value());
  dom.free(a1.value());
}

// A request above 4 GiB must be created at its full size.  Where the machine
// cannot commit that much the allocation may be refused for capacity, but it
// must not come back as a mapping failure caused by a truncated size.
void test_shared_allocation_above_4gib() {
  SharedMemoryDomain dom(0);
  const std::uint64_t size = (1ULL << 32) + 4096;
  auto a = dom.allocate(size, 64);
  if (a.ok()) {
    CHECK_EQ((long long)a.value().committed, (long long)size);
    auto* p = static_cast<unsigned char*>(a.value().host_map);
    p[size - 1] = 0x5A;  // the last byte is inside the mapping
    CHECK_TRUE(p[size - 1] == 0x5A);
    dom.free(a.value());
  } else {
    CHECK_TRUE(a.error() == ErrorCode::out_of_capacity);
  }
}
#endif

}  // namespace

int main() {
  test_domain_cap_spans_namespaces();
  test_pool_reuse_keeps_no_reservation();
  test_pooled_commitment_follows_the_owner();
  test_unknown_namespace_is_rejected();
  test_namespace_can_forbid_export();
  test_external_and_imported_release_keeps_accounting();
  test_migrating_borrowed_memory();
  test_handle_of_another_runtime_is_refused();
  test_exported_backing_is_not_recycled();
#if defined(_WIN32)
  test_file_backend_names_and_lifetime();
  test_file_import_stays_inside_the_base_directory();
  test_shared_allocation_never_aliases_an_existing_mapping();
  test_shared_allocation_above_4gib();
#endif
  return ubtest::report("regressions");
}
