// Shutdown order, pool and quota accounting, access rules, migration against
// addresses in use, statistics under concurrency, and backend edge cases.
#include "unified_buffer/runtime.hpp"
#include "unified_buffer/buffer.hpp"
#include "unified_buffer/export.hpp"
#include "unified_buffer/backends/file_backend.hpp"
#include "test_framework.hpp"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#endif

using namespace unified_buffer;

namespace {

constexpr std::uint64_t kKiB = 1024;

AllocationRequest request(std::uint64_t size, bool pooled, MemoryDomain domain = MemoryDomain::HOST) {
  AllocationRequest req;
  req.size = size;
  req.domain = domain;
  req.flags.pooled = pooled;
  req.flags.zero_on_alloc = false;
  return req;
}

RuntimeStats stats(const Runtime& rt) { return rt.stats().value_or({}); }

void fill(BufferHandle& h, unsigned char value) {
  std::vector<unsigned char> src(h.size(), value);
  CHECK_TRUE(h.copy_from(src.data(), 0, src.size()).ok());
}

// ---------------------------------------------------------------------------
// Accounting and the pool
// ---------------------------------------------------------------------------
void test_peak_is_the_highest_total() {
  Runtime rt;
  {
    auto a = rt.allocate(request(1024 * kKiB, false));
    CHECK_TRUE(a.ok());
    CHECK_EQ(stats(rt).peak_bytes, 1024 * kKiB);
    auto b = rt.allocate(request(512 * kKiB, false, MemoryDomain::SHARED_HOST));
    CHECK_TRUE(b.ok());
    CHECK_EQ(stats(rt).peak_bytes, 1536 * kKiB);
  }
  auto c = rt.allocate(request(64 * kKiB, false));
  CHECK_TRUE(c.ok());
  CHECK_EQ(stats(rt).peak_bytes, 1536 * kKiB);
  CHECK_EQ(stats(rt).bytes_committed, 64 * kKiB);
}

// Memory a namespace put into the pool is already part of its quota.
void test_a_full_quota_can_reuse_its_own_pooled_block() {
  Runtime rt;
  NamespaceConfig cfg; cfg.name = "tight"; cfg.host_quota = 64 * kKiB;
  auto made = rt.create_namespace(cfg);
  CHECK_TRUE(made.ok());
  auto req = request(64 * kKiB, true);
  req.ns = 2;
  for (int i = 0; i < 3; ++i) {
    auto r = rt.allocate(req);
    CHECK_TRUE(r.ok());
    if (r.ok()) r.value().release();
  }
  CHECK_EQ(stats(rt).pool_hits, 2);
}

// A slot the quota refuses was not served from the pool.
void test_a_refused_checkout_is_not_a_hit() {
  Runtime rt;
  NamespaceConfig cfg; cfg.name = "small"; cfg.host_quota = 40 * kKiB;
  CHECK_TRUE(rt.create_namespace(cfg).ok());
  auto big = rt.allocate(request(64 * kKiB, true));
  CHECK_TRUE(big.ok());
  if (big.ok()) big.value().release();
  auto req = request(36 * kKiB, true);  // the same class as 64 KiB
  req.ns = 2;
  auto r = rt.allocate(req);
  CHECK_TRUE(r.ok());
  CHECK_EQ(stats(rt).pool_hits, 0);
  CHECK_EQ(stats(rt).pool_misses, 2);
}

void test_pool_class_limits() {
  RuntimeConfig window;
  window.pool.max_class_size = 64 * kKiB;
  Runtime a(window);
  auto big = a.allocate(request(128 * kKiB, true));
  CHECK_TRUE(big.ok());
  if (big.ok()) big.value().release();
  CHECK_EQ(stats(a).pooled_bytes, 0);  // above the largest class

  RuntimeConfig listed;
  listed.pool.size_classes = {1024 * kKiB, 16 * kKiB};
  Runtime b(listed);
  auto first = b.allocate(request(16 * kKiB, true));
  CHECK_TRUE(first.ok());
  if (first.ok()) first.value().release();
  auto second = b.allocate(request(5 * kKiB, true));  // the 16 KiB class too
  CHECK_TRUE(second.ok());
  CHECK_EQ(stats(b).pool_hits, 1);
  auto above = b.allocate(request(2048 * kKiB, true));
  CHECK_TRUE(above.ok());
  if (above.ok()) above.value().release();
  CHECK_EQ(stats(b).pooled_bytes, 0);
}

void test_the_request_decides_the_zeroing_at_release() {
  Runtime rt;
  auto req = request(64 * kKiB, true);
  req.zeroing = ZeroingPolicy::ON_RELEASE;
  auto secret = rt.allocate(req);
  CHECK_TRUE(secret.ok());
  if (!secret.ok()) return;
  fill(secret.value(), 0xA5);
  secret.value().release();
  auto next = rt.allocate(request(64 * kKiB, true));
  CHECK_TRUE(next.ok());
  if (!next.ok()) return;
  CHECK_EQ(stats(rt).pool_hits, 1);
  std::vector<unsigned char> seen(64 * kKiB, 1);
  CHECK_TRUE(next.value().copy_to(seen.data(), 0, seen.size()).ok());
  CHECK_TRUE(seen == std::vector<unsigned char>(64 * kKiB, 0));
}

void test_statistics_are_counted() {
  Runtime rt;
  auto a = rt.allocate(request(4 * kKiB, false));
  auto b = rt.allocate(request(4 * kKiB, false));
  CHECK_TRUE(a.ok() && b.ok());
  CHECK_EQ(stats(rt).reservations, 2);
  auto moved = rt.migrate(a.value(), MemoryDomain::SHARED_HOST);
  CHECK_TRUE(moved.ok());
  CHECK_FALSE(a.value().map(AccessMode::READ).ok());
  CHECK_EQ(stats(rt).stale_generation_rejections, 1);
  b.value().release();
  CHECK_FALSE(b.value().verify().ok());
  CHECK_EQ(stats(rt).stale_handle_rejections, 1);
}

void test_counters_under_concurrency() {
  Runtime rt;
  constexpr int kThreads = 8, kRounds = 5000;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&rt] {
      for (int i = 0; i < kRounds; ++i) {
        auto r = rt.allocate(request(4 * kKiB, (i % 2) == 0));
        if (r.ok()) r.value().release();
      }
    });
  }
  for (auto& t : threads) t.join();
  const auto s = stats(rt);
  CHECK_EQ(s.total_allocations, kThreads * kRounds);
  CHECK_EQ(s.total_frees, kThreads * kRounds);
  CHECK_EQ(s.pool_hits + s.pool_misses, kThreads * kRounds / 2);
  CHECK_EQ(s.bytes_requested, kThreads * kRounds * 4 * kKiB);
  CHECK_TRUE(rt.pool_trim().ok());
  CHECK_EQ(stats(rt).bytes_committed, 0);
}

void test_errors_say_what_happened() {
  RuntimeConfig cfg;
  cfg.host_cap = 64 * kKiB;
  Runtime rt(cfg);
  auto r = rt.allocate(request(128 * kKiB, false));
  CHECK_FALSE(r.ok());
  CHECK_FALSE(r.message().empty());
}

void test_the_decision_log_is_bounded() {
  Runtime rt;
  for (int i = 0; i < 4200; ++i) { auto r = rt.allocate(request(64, false)); }
  auto d = rt.decisions();
  CHECK_TRUE(d.ok());
  if (d.ok()) CHECK_EQ(d.value().size(), 4096);
}

// ---------------------------------------------------------------------------
// Shutdown
// ---------------------------------------------------------------------------
void test_release_after_shutdown_returns_the_memory() {
  Runtime rt;
  auto a = rt.allocate(request(64 * kKiB, true));
  CHECK_TRUE(a.ok());
  if (!a.ok()) return;
  fill(a.value(), 0x3C);
  rt.shutdown();
  // The buffer outlives the shutdown until its last handle is gone.
  unsigned char byte = 0;
  CHECK_TRUE(a.value().copy_to(&byte, 0, 1).ok());
  CHECK_TRUE(byte == 0x3C);
  CHECK_TRUE(a.value().verify().ok());
  a.value().release();
  CHECK_EQ(stats(rt).pooled_bytes, 0);
  CHECK_EQ(stats(rt).host_bytes, 0);
  CHECK_FALSE(rt.allocate(request(64, false)).ok());
}

// Runs `op` on a buffer of generation 1 in several threads while the buffer
// migrates.  `op` returns the generation it was given, or 0 when it was refused.
// Counts the results that belong to the generation the migration made.
template <class Op>
int results_of_the_next_generation(Op op) {
  constexpr int kThreads = 3;
  std::atomic<int> wrong{0};
  Runtime rt;
  for (int round = 0; round < 300; ++round) {
    auto req = request(4 * kKiB, false);
    req.flags.exportable = true;
    auto r = rt.allocate(req);
    CHECK_TRUE(r.ok());
    if (!r.ok()) break;
    const BufferHandle& first = r.value();
    const auto desc = rt.export_buffer(first);
    CHECK_TRUE(desc.ok());
    if (!desc.ok()) break;
    std::atomic<int> running{0};
    std::atomic<bool> moved{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&] {
        for (bool started = false; !moved.load();) {
          if (op(rt, first, desc.value()) > 1) ++wrong;
          if (!started) { started = true; ++running; }
        }
      });
    }
    while (running.load() < kThreads) std::this_thread::yield();
    auto m = rt.migrate(first, MemoryDomain::SHARED_HOST);
    moved.store(true);
    for (auto& th : threads) th.join();
    CHECK_TRUE(m.ok() && m.value().generation() == 2);
  }
  return wrong.load();
}

// A handle or descriptor of generation 1 must not lead to the buffer that a
// migration on another thread makes at the same moment.
void test_a_racing_migration_leaves_no_way_past_the_generation() {
  CHECK_EQ(results_of_the_next_generation([](Runtime& rt, const BufferHandle& h, const ExportDescriptor&) {
    auto d = rt.export_buffer(h);
    return d.ok() ? d.value().generation : 0;
  }), 0);
  CHECK_EQ(results_of_the_next_generation([](Runtime& rt, const BufferHandle&, const ExportDescriptor& desc) {
    auto i = rt.import(desc);
    return i.ok() ? i.value().generation() : 0;
  }), 0);
  CHECK_EQ(results_of_the_next_generation([](Runtime& rt, const BufferHandle& h, const ExportDescriptor&) {
    auto same = rt.migrate(h, MemoryDomain::HOST);  // it is there already
    return same.ok() ? same.value().generation() : 0;
  }), 0);
}

// A migrated buffer keeps the alignment it states.  A mapped view cannot have
// more than 64 KiB, so such a migration is refused and the buffer stays.
void test_migration_keeps_the_stated_alignment() {
  Runtime rt;
  constexpr std::uint64_t kAlignment = 128 * kKiB;
  ExternalMemoryDesc ext;
  ext.pointer = _aligned_malloc(4 * kKiB, kAlignment);
  ext.size = 4 * kKiB;
  ext.alignment = kAlignment;
  auto r = rt.wrap_external(ext);
  CHECK_TRUE(r.ok());
  for (MemoryDomain target : {MemoryDomain::SHARED_HOST, MemoryDomain::MMAP_STORAGE}) {
    auto m = rt.migrate(r.value(), target);
    CHECK_TRUE(!m.ok() && m.error() == ErrorCode::alignment_error);
    CHECK_TRUE(r.value().host_data() == ext.pointer);
  }
  CHECK_EQ(stats(rt).bytes_committed, 0);
  r.value().release();
  _aligned_free(ext.pointer);  // borrowed: still the caller's
}

// invalidate() meets buffers whose last handle is just being dropped.
void test_invalidate_during_release() {
  Runtime rt;
  std::atomic<std::uint64_t> hi{0}, lo{0};
  std::atomic<bool> done{false};
  std::thread other([&] {
    while (!done.load()) {
      const auto r = rt.invalidate(BufferId{hi.load(), lo.load()});
      if (!r.ok() && r.error() != ErrorCode::stale_handle && r.error() != ErrorCode::resource_busy) CHECK_TRUE(false);
    }
  });
  for (int i = 0; i < 20000; ++i) {
    auto r = rt.allocate(request(64, false));
    if (!r.ok()) break;
    hi.store(r.value().id().hi);
    lo.store(r.value().id().lo);
    r.value().release();
  }
  done.store(true);
  other.join();
  CHECK_EQ(stats(rt).total_frees, 20000);
  CHECK_EQ(stats(rt).active_buffers, 0);
}

// ---------------------------------------------------------------------------
// Access, state and migration
// ---------------------------------------------------------------------------
void test_read_only_buffers_refuse_every_kind_of_writing() {
  Runtime rt;
  auto req = request(4 * kKiB, false);
  req.access = AccessMode::READ;
  auto r = rt.allocate(req);
  CHECK_TRUE(r.ok());
  if (!r.ok()) return;
  auto& h = r.value();
  auto m = h.map(AccessMode::READ_WRITE);
  CHECK_TRUE(!m.ok() && m.error() == ErrorCode::permission_failure);
  auto v = h.view(0, 16, AccessMode::READ_WRITE);
  CHECK_TRUE(!v.ok() && v.error() == ErrorCode::permission_failure);
  auto l = h.acquire_write();
  CHECK_TRUE(!l.ok() && l.error() == ErrorCode::permission_failure);
  CHECK_TRUE(h.map(AccessMode::READ).ok());
  CHECK_TRUE(h.view(0, 16, AccessMode::READ).ok());
  CHECK_TRUE(h.acquire_read().ok());
}

// Migration frees the old backing, so an address in use has to stop it.
void test_migration_waits_for_addresses_in_use() {
  Runtime rt;
  auto r = rt.allocate(request(64 * kKiB, false));
  CHECK_TRUE(r.ok());
  if (!r.ok()) return;
  auto& h = r.value();
  fill(h, 0x77);
  {
    auto m = h.map(AccessMode::READ);
    CHECK_TRUE(m.ok());
    auto moved = rt.migrate(h, MemoryDomain::SHARED_HOST);
    CHECK_TRUE(!moved.ok() && moved.error() == ErrorCode::resource_busy);
  }
  {
    auto v = h.view(16, 16, AccessMode::READ);
    CHECK_TRUE(v.ok());
    auto moved = rt.migrate(h, MemoryDomain::SHARED_HOST);
    CHECK_TRUE(!moved.ok() && moved.error() == ErrorCode::resource_busy);
  }
  {
    auto l = h.acquire_read();
    CHECK_TRUE(l.ok());
    auto moved = rt.migrate(h, MemoryDomain::SHARED_HOST);
    CHECK_TRUE(!moved.ok() && moved.error() == ErrorCode::lease_conflict);
  }
  CHECK_TRUE(h.domain() == MemoryDomain::HOST);
  auto moved = rt.migrate(h, MemoryDomain::SHARED_HOST);
  CHECK_TRUE(moved.ok());
  if (!moved.ok()) return;
  std::vector<unsigned char> out(64 * kKiB);
  CHECK_TRUE(moved.value().copy_to(out.data(), 0, out.size()).ok());
  CHECK_TRUE(out == std::vector<unsigned char>(64 * kKiB, 0x77));
  CHECK_TRUE(h.host_data() == nullptr);  // the old handle has no address any more
}

void test_state_follows_the_remaining_use() {
  Runtime rt;
  auto r = rt.allocate(request(4 * kKiB, false));
  CHECK_TRUE(r.ok());
  if (!r.ok()) return;
  auto& h = r.value();
  auto m = h.map(AccessMode::READ);
  auto l = h.acquire_write();
  CHECK_TRUE(m.ok() && l.ok());
  CHECK_TRUE(h.state() == BufferState::IN_USE);
  l.value().release();
  CHECK_TRUE(h.state() == BufferState::MAPPED);
  auto read = h.acquire_read();
  CHECK_TRUE(read.ok());
  m.value().release();
  CHECK_TRUE(h.state() == BufferState::IN_USE);
  read.value().release();
  CHECK_TRUE(h.state() == BufferState::ALLOCATED);
}

void test_copy_to_offsets_the_destination() {
  Runtime rt;
  auto r = rt.allocate(request(4 * kKiB, false));
  CHECK_TRUE(r.ok());
  if (!r.ok()) return;
  fill(r.value(), 0x42);
  std::vector<unsigned char> dst(16 * kKiB, 0);
  CHECK_TRUE(r.value().copy_to(dst.data(), 8 * kKiB, 4 * kKiB).ok());
  CHECK_TRUE(dst[8 * kKiB - 1] == 0 && dst[8 * kKiB] == 0x42 && dst[12 * kKiB - 1] == 0x42 && dst[12 * kKiB] == 0);
}

void test_moved_from_guards_have_no_address() {
  Runtime rt;
  auto r = rt.allocate(request(4 * kKiB, false));
  CHECK_TRUE(r.ok());
  if (!r.ok()) return;
  auto m = r.value().map(AccessMode::READ);
  auto v = r.value().view(0, 16, AccessMode::READ);
  CHECK_TRUE(m.ok() && v.ok());
  BufferMap map = std::move(m.value());
  BufferView view = std::move(v.value());
  CHECK_TRUE(map.data() != nullptr && view.data() != nullptr);
  CHECK_TRUE(m.value().data() == nullptr && v.value().data() == nullptr);
}

// ---------------------------------------------------------------------------
// Import and external memory
// ---------------------------------------------------------------------------
void test_import_checks_the_buffer_not_the_claim() {
  Runtime rt;
  NamespaceConfig cfg; cfg.name = "tenant";
  CHECK_TRUE(rt.create_namespace(cfg).ok());
  auto req = request(4 * kKiB, false);
  req.ns = 2;
  req.flags.exportable = true;
  auto r = rt.allocate(req);
  CHECK_TRUE(r.ok());
  if (!r.ok()) return;
  // Made up from the id alone, for a buffer that was never exported.
  ExportDescriptor forged;
  forged.buffer_id = r.value().id();
  forged.generation = r.value().generation();
  forged.ns = 2;
  forged.size = 4 * kKiB;
  forged.handle_kind = "local";
  auto taken = rt.import(forged, 2);
  CHECK_TRUE(!taken.ok() && taken.error() == ErrorCode::permission_failure);
  auto real = rt.export_buffer(r.value());
  CHECK_TRUE(real.ok());
  if (!real.ok()) return;
  // An exported one, claimed for the wrong namespace.
  auto wrong = real.value();
  wrong.ns = kDefaultNamespace;
  auto crossed = rt.import(wrong, kDefaultNamespace);
  CHECK_TRUE(!crossed.ok() && crossed.error() == ErrorCode::permission_failure);
  CHECK_TRUE(rt.import(real.value(), 2).ok());
  r.value().release();
  CHECK_EQ(stats(rt).active_buffers, 0);  // no refused import kept a reference
}

void test_import_verifies_the_alignment() {
  Runtime rt;
  auto req = request(4 * kKiB, false, MemoryDomain::SHARED_HOST);
  req.flags.exportable = true;
  auto r = rt.allocate(req);
  CHECK_TRUE(r.ok());
  if (!r.ok()) return;
  auto d = rt.export_buffer(r.value());
  CHECK_TRUE(d.ok());
  if (!d.ok()) return;
  CHECK_TRUE(rt.import(d.value()).ok());
  d.value().alignment = 1ULL << 46;
  auto bad = rt.import(d.value());
  CHECK_TRUE(!bad.ok() && bad.error() == ErrorCode::import_failure);
}

// A migrated import is an allocation of the runtime: it takes a slot of the
// namespace's allocation-count quota and gives it back.
void test_a_migrated_import_counts_as_an_allocation() {
  Runtime rt;
  NamespaceConfig nsc;
  nsc.name = "counted";
  nsc.allocation_count_quota = 2;
  auto ns = rt.create_namespace(nsc);
  CHECK_TRUE(ns.ok());
  if (!ns.ok()) return;
  auto req = request(64 * kKiB, false, MemoryDomain::SHARED_HOST);
  req.ns = ns.value();
  req.flags.exportable = true;
  auto source = rt.allocate(req);  // the first slot
  CHECK_TRUE(source.ok());
  if (!source.ok()) return;
  auto d = rt.export_buffer(source.value());
  CHECK_TRUE(d.ok());
  if (!d.ok()) return;
  auto a = rt.import(d.value(), ns.value());
  auto b = rt.import(d.value(), ns.value());
  CHECK_TRUE(a.ok() && b.ok());
  if (!a.ok() || !b.ok()) return;
  auto moved = rt.migrate(a.value(), MemoryDomain::HOST);  // the second slot
  CHECK_TRUE(moved.ok());
  if (!moved.ok()) return;
  auto refused = rt.migrate(b.value(), MemoryDomain::HOST);
  CHECK_TRUE(!refused.ok() && refused.error() == ErrorCode::quota_exceeded);
  CHECK_EQ(stats(rt).host_bytes, 64 * kKiB);
  CHECK_TRUE(b.value().host_data() != nullptr);  // the refused buffer is as it was
  a.value().release();
  moved.value().release();
  CHECK_TRUE(rt.migrate(b.value(), MemoryDomain::HOST).ok());
}

void test_import_refuses_a_segment_smaller_than_declared() {
  Runtime rt;
  auto req = request(4 * kKiB, false, MemoryDomain::SHARED_HOST);
  req.flags.exportable = true;
  auto r = rt.allocate(req);
  CHECK_TRUE(r.ok());
  if (!r.ok()) return;
  auto d = rt.export_buffer(r.value());
  CHECK_TRUE(d.ok());
  if (!d.ok()) return;
  for (std::uint64_t size : {std::uint64_t{8} * kKiB, std::uint64_t{1} << 48}) {
    d.value().size = size;
    auto bad = rt.import(d.value());
    CHECK_TRUE(!bad.ok() && bad.error() == ErrorCode::import_failure);
  }
}

void test_wrap_external_checks_the_alignment() {
  Runtime rt;
  alignas(64) unsigned char memory[256] = {};
  ExternalMemoryDesc ext;
  ext.pointer = memory; ext.size = 128;
  ext.alignment = 48;
  auto odd = rt.wrap_external(ext);
  CHECK_TRUE(!odd.ok() && odd.error() == ErrorCode::alignment_error);
  ext.alignment = 64;
  CHECK_TRUE(rt.wrap_external(ext).ok());
  ext.pointer = memory + 8;
  auto off = rt.wrap_external(ext);
  CHECK_TRUE(!off.ok() && off.error() == ErrorCode::alignment_error);
}

#if defined(_WIN32)
void test_an_adopted_view_is_unmapped() {
  Runtime rt;
  HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 64 * 1024, nullptr);
  CHECK_TRUE(map != nullptr);
  void* view = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 64 * 1024);
  CHECK_TRUE(view != nullptr);
  ExternalMemoryDesc ext;
  ext.pointer = view; ext.size = 64 * kKiB; ext.domain = MemoryDomain::SHARED_HOST; ext.ownership = ExternalOwnership::ADOPT;
  auto w = rt.wrap_external(ext);
  CHECK_TRUE(w.ok());
  if (w.ok()) w.value().release();
  CHECK_FALSE(UnmapViewOfFile(view));  // the runtime already did
  CloseHandle(map);
}

std::size_t files_in(const std::filesystem::path& dir) {
  std::size_t n = 0;
  for (const auto& e : std::filesystem::directory_iterator(dir)) { (void)e; ++n; }
  return n;
}

// The user's temp directory can have a name outside the system code page.
void test_files_below_a_unicode_temp_directory() {
  wchar_t saved[MAX_PATH + 1] = {};
  GetEnvironmentVariableW(L"TMP", saved, MAX_PATH);
  const auto dir = std::filesystem::temp_directory_path() /
                   (L"ub-w\u00f6rk-\u4fdd\u5b58-" + std::to_wstring(GetCurrentProcessId()));
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  SetEnvironmentVariableW(L"TMP", dir.c_str());
  {
    Runtime rt;
    auto req = request(64 * kKiB, false, MemoryDomain::MMAP_STORAGE);
    req.flags.exportable = true;
    auto r = rt.allocate(req);
    CHECK_TRUE(r.ok());
    if (r.ok()) {
      fill(r.value(), 0x5D);
      CHECK_EQ(files_in(dir), 1);
      auto d = rt.export_buffer(r.value());
      CHECK_TRUE(d.ok());
      auto again = rt.import(d.value());
      CHECK_TRUE(again.ok());
      unsigned char byte = 0;
      if (again.ok()) CHECK_TRUE(again.value().copy_to(&byte, 0, 1).ok() && byte == 0x5D);
    }
    // Replacing a runtime ends the old one, also while a buffer of it is alive:
    // the file in its pool goes away.
    auto kept = rt.allocate(request(4 * kKiB, false));
    auto pooled = rt.allocate(request(64 * kKiB, true, MemoryDomain::MMAP_STORAGE));
    CHECK_TRUE(kept.ok() && pooled.ok());
    const std::size_t before = files_in(dir);
    if (pooled.ok()) pooled.value().release();
    CHECK_EQ(files_in(dir), before);
    rt = Runtime();
    CHECK_EQ(files_in(dir), before - 1);
  }
  SetEnvironmentVariableW(L"TMP", saved[0] ? saved : nullptr);
  std::filesystem::remove_all(dir, ec);
}
#endif

// ---------------------------------------------------------------------------
// CUDA
// ---------------------------------------------------------------------------
void test_cuda_alignment_and_addresses() {
  Runtime rt;
  auto devs = rt.devices();
  if (!devs.ok() || devs.value().empty() || !devs.value()[0].available) {
    std::printf("  [skip] CUDA device not available\n");
    return;
  }
  for (MemoryDomain domain : {MemoryDomain::DEVICE, MemoryDomain::PINNED_HOST}) {
    std::vector<BufferHandle> held;
    for (int i = 0; i < 8; ++i) {
      auto req = request(300, false, domain);
      req.alignment = 4096;
      req.device.index = domain == MemoryDomain::DEVICE ? devs.value()[0].index : -1;
      auto r = rt.allocate(req);
      CHECK_TRUE(r.ok());
      if (!r.ok()) continue;
      const void* p = domain == MemoryDomain::DEVICE ? r.value().device_pointer().value_or(nullptr) : r.value().host_data();
      CHECK_TRUE(p != nullptr && reinterpret_cast<std::uintptr_t>(p) % 4096 == 0);
      // Device memory has no CPU address.
      if (domain == MemoryDomain::DEVICE) CHECK_TRUE(r.value().host_data() == nullptr);
      fill(r.value(), static_cast<unsigned char>(i + 1));
      held.push_back(std::move(r.value()));
    }
    for (std::size_t i = 0; i < held.size(); ++i) {
      std::vector<unsigned char> out(300);
      // From another thread: the current device is per thread.
      std::thread([&] { CHECK_TRUE(held[i].copy_to(out.data(), 0, out.size()).ok()); }).join();
      CHECK_TRUE(out == std::vector<unsigned char>(300, static_cast<unsigned char>(i + 1)));
    }
  }
  CHECK_EQ(stats(rt).device_bytes, 0);
  auto backends = rt.backends();
  CHECK_TRUE(backends.ok());
  if (backends.ok())
    for (const auto& b : backends.value())
      if (b.id == BackendId::CUDA) CHECK_TRUE(b.capabilities.has(Capability::DEVICE_READABLE) && b.capabilities.has(Capability::PINNED));
}

}  // namespace

struct Case { const char* name; void (*run)(); };
const Case kCases[] = {
  {"peak_is_the_highest_total", test_peak_is_the_highest_total},
  {"a_full_quota_can_reuse_its_own_pooled_block", test_a_full_quota_can_reuse_its_own_pooled_block},
  {"a_refused_checkout_is_not_a_hit", test_a_refused_checkout_is_not_a_hit},
  {"pool_class_limits", test_pool_class_limits},
  {"the_request_decides_the_zeroing_at_release", test_the_request_decides_the_zeroing_at_release},
  {"statistics_are_counted", test_statistics_are_counted},
  {"counters_under_concurrency", test_counters_under_concurrency},
  {"errors_say_what_happened", test_errors_say_what_happened},
  {"the_decision_log_is_bounded", test_the_decision_log_is_bounded},
  {"release_after_shutdown_returns_the_memory", test_release_after_shutdown_returns_the_memory},
  {"read_only_buffers_refuse_every_kind_of_writing", test_read_only_buffers_refuse_every_kind_of_writing},
  {"migration_waits_for_addresses_in_use", test_migration_waits_for_addresses_in_use},
  {"state_follows_the_remaining_use", test_state_follows_the_remaining_use},
  {"copy_to_offsets_the_destination", test_copy_to_offsets_the_destination},
  {"moved_from_guards_have_no_address", test_moved_from_guards_have_no_address},
  {"import_checks_the_buffer_not_the_claim", test_import_checks_the_buffer_not_the_claim},
  {"import_verifies_the_alignment", test_import_verifies_the_alignment},
  {"a_migrated_import_counts_as_an_allocation", test_a_migrated_import_counts_as_an_allocation},
  {"import_refuses_a_segment_smaller_than_declared", test_import_refuses_a_segment_smaller_than_declared},
  {"wrap_external_checks_the_alignment", test_wrap_external_checks_the_alignment},
#if defined(_WIN32)
  {"an_adopted_view_is_unmapped", test_an_adopted_view_is_unmapped},
  {"files_below_a_unicode_temp_directory", test_files_below_a_unicode_temp_directory},
#endif
  {"cuda_alignment_and_addresses", test_cuda_alignment_and_addresses},
  {"invalidate_during_release", test_invalidate_during_release},
  {"a_racing_migration_leaves_no_way_past_the_generation", test_a_racing_migration_leaves_no_way_past_the_generation},
  {"migration_keeps_the_stated_alignment", test_migration_keeps_the_stated_alignment},
};

// Runs every case, or only the one named on the command line.
int main(int argc, char** argv) {
  int ran = 0;
  for (const Case& c : kCases) {
    if (argc > 1 && std::strcmp(argv[1], c.name) != 0) continue;
    c.run();
    ++ran;
  }
  CHECK_TRUE(ran > 0);
  return ubtest::report("resilience");
}
