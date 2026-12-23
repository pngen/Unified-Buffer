#include "unified_buffer/runtime.hpp"
#include "unified_buffer/buffer.hpp"
#include "unified_buffer/export.hpp"
#include "unified_buffer/telemetry.hpp"
#include "unified_buffer/version.hpp"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <unordered_map>
#include <chrono>
#include <charconv>
#include <optional>

using namespace unified_buffer;

namespace {

std::vector<std::string> split(const std::string& s) {
  std::vector<std::string> out;
  std::istringstream iss(s);
  std::string tok;
  while (iss >> tok) out.push_back(tok);
  return out;
}

// The whole token has to be a number: "12abc" is an error, not 12.
std::optional<std::uint64_t> parse_number(const std::string& s) {
  std::uint64_t v = 0;
  const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
  if (r.ec != std::errc() || r.ptr != s.data() + s.size()) return std::nullopt;
  return v;
}

std::optional<MemoryDomain> parse_domain(const std::string& s) {
  if (s == "host") return MemoryDomain::HOST;
  if (s == "pinned") return MemoryDomain::PINNED_HOST;
  if (s == "device") return MemoryDomain::DEVICE;
  if (s == "shared") return MemoryDomain::SHARED_HOST;
  if (s == "file") return MemoryDomain::MMAP_STORAGE;
  return std::nullopt;
}

void print_domain_info(const DomainInfo& d) {
  std::printf("  %-14s backend=%-16s enabled=%d caps=%llu total=%llu free=%llu\n",
    d.name.c_str(), std::string(to_string(d.backend)).c_str(), (int)d.enabled,
    (unsigned long long)d.capabilities.mask(), (unsigned long long)d.total_capacity, (unsigned long long)d.free);
}

void print_stats(const RuntimeStats& s) {
  std::printf("version=%s closed=%d\n", s.version.c_str(), (int)s.closed);
  std::printf("active_buffers=%llu outstanding_allocations=%llu\n", (unsigned long long)s.active_buffers, (unsigned long long)s.outstanding_allocations);
  std::printf("total_allocations=%llu total_frees=%llu failed_allocations=%llu\n", (unsigned long long)s.total_allocations, (unsigned long long)s.total_frees, (unsigned long long)s.failed_allocations);
  std::printf("bytes_requested=%llu bytes_committed=%llu peak_bytes=%llu\n", (unsigned long long)s.bytes_requested, (unsigned long long)s.bytes_committed, (unsigned long long)s.peak_bytes);
  std::printf("host=%llu pinned=%llu device=%llu shared=%llu file=%llu\n", (unsigned long long)s.host_bytes, (unsigned long long)s.pinned_host_bytes, (unsigned long long)s.device_bytes, (unsigned long long)s.shared_host_bytes, (unsigned long long)s.file_backed_bytes);
  std::printf("pooled=%llu idle_pooled=%llu pool_hits=%llu pool_misses=%llu pool_evictions=%llu\n", (unsigned long long)s.pooled_bytes, (unsigned long long)s.idle_pooled_bytes, (unsigned long long)s.pool_hits, (unsigned long long)s.pool_misses, (unsigned long long)s.pool_evictions);
  std::printf("map_count=%llu unmap_count=%llu export_count=%llu import_count=%llu\n", (unsigned long long)s.map_count, (unsigned long long)s.unmap_count, (unsigned long long)s.export_count, (unsigned long long)s.import_count);
  std::printf("copy_operations=%llu bytes_copied=%llu migration_count=%llu zero_operations=%llu\n", (unsigned long long)s.copy_operations, (unsigned long long)s.bytes_copied, (unsigned long long)s.migration_count, (unsigned long long)s.zero_operations);
  std::printf("integrity_checks=%llu integrity_failures=%llu stale_handle_rejections=%llu stale_generation_rejections=%llu\n", (unsigned long long)s.integrity_checks, (unsigned long long)s.integrity_failures, (unsigned long long)s.stale_handle_rejections, (unsigned long long)s.stale_generation_rejections);
  std::printf("quota_rejections=%llu lease_conflicts=%llu\n", (unsigned long long)s.quota_rejections, (unsigned long long)s.lease_conflicts);
}

void print_stats_json(const RuntimeStats& s) {
  std::printf("{\"version\":\"%s\",\"closed\":%d,\"active_buffers\":%llu,\"outstanding_allocations\":%llu,\"total_allocations\":%llu,\"total_frees\":%llu,\"failed_allocations\":%llu,\"bytes_requested\":%llu,\"bytes_committed\":%llu,\"peak_bytes\":%llu,\"host_bytes\":%llu,\"pinned_host_bytes\":%llu,\"device_bytes\":%llu,\"shared_host_bytes\":%llu,\"file_backed_bytes\":%llu,\"pooled_bytes\":%llu,\"idle_pooled_bytes\":%llu,\"pool_hits\":%llu,\"pool_misses\":%llu,\"pool_evictions\":%llu,\"map_count\":%llu,\"unmap_count\":%llu,\"export_count\":%llu,\"import_count\":%llu,\"migration_count\":%llu,\"copy_operations\":%llu,\"bytes_copied\":%llu,\"stale_handle_rejections\":%llu,\"stale_generation_rejections\":%llu,\"quota_rejections\":%llu,\"lease_conflicts\":%llu}\n",
    s.version.c_str(), (int)s.closed, (unsigned long long)s.active_buffers, (unsigned long long)s.outstanding_allocations, (unsigned long long)s.total_allocations, (unsigned long long)s.total_frees, (unsigned long long)s.failed_allocations, (unsigned long long)s.bytes_requested, (unsigned long long)s.bytes_committed, (unsigned long long)s.peak_bytes, (unsigned long long)s.host_bytes, (unsigned long long)s.pinned_host_bytes, (unsigned long long)s.device_bytes, (unsigned long long)s.shared_host_bytes, (unsigned long long)s.file_backed_bytes, (unsigned long long)s.pooled_bytes, (unsigned long long)s.idle_pooled_bytes, (unsigned long long)s.pool_hits, (unsigned long long)s.pool_misses, (unsigned long long)s.pool_evictions, (unsigned long long)s.map_count, (unsigned long long)s.unmap_count, (unsigned long long)s.export_count, (unsigned long long)s.import_count, (unsigned long long)s.migration_count, (unsigned long long)s.copy_operations, (unsigned long long)s.bytes_copied, (unsigned long long)s.stale_handle_rejections, (unsigned long long)s.stale_generation_rejections, (unsigned long long)s.quota_rejections, (unsigned long long)s.lease_conflicts);
}

bool selftest(Runtime& rt) {
  auto before = rt.stats();  // the shell can hold buffers and pooled memory of its own
  AllocationRequest req; req.size = 1 << 20; req.domain = MemoryDomain::HOST; req.flags.pooled = false;
  auto r = rt.allocate(req);
  if (!r.ok()) { std::printf("selftest: allocation failed: %s\n", r.message().c_str()); return false; }
  BufferHandle h = std::move(r.value());
  auto m = h.map(AccessMode::READ_WRITE);
  if (m.ok()) { unsigned char* p = static_cast<unsigned char*>(m.value().data()); for (int i = 0; i < (1 << 20); ++i) p[i] = (unsigned char)(i * 7 + 1); m.value().release(); }
  auto c = h.checksum();
  auto v = h.verify();
  h.release();
  auto s = rt.stats();
  bool check = before.ok() && s.ok() && s.value().active_buffers == before.value().active_buffers && s.value().host_bytes == before.value().host_bytes;
  const bool pass = m.ok() && c.ok() && v.ok() && check;
  std::printf("selftest: %s (checksum=0x%x)\n", pass ? "PASS" : "FAIL", c.ok() ? c.value() : 0);
  return pass;
}

bool benchmark(Runtime& rt) {
  using clock = std::chrono::high_resolution_clock;
  const int iters = 200000;
  volatile unsigned char sink = 0;
  auto t0 = clock::now();
  for (int i = 0; i < iters; ++i) {
    AllocationRequest req; req.size = 4096; req.domain = MemoryDomain::HOST; req.flags.pooled = false;
    auto r = rt.allocate(req);
    if (!r.ok()) { std::printf("benchmark: allocation failed: %s\n", r.message().c_str()); return false; }
    BufferHandle h = std::move(r.value());
    sink ^= *static_cast<volatile unsigned char*>(const_cast<void*>(h.host_data()));
    h.release();
  }
  auto t1 = clock::now();
  double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  std::printf("bench,host_alloc_free_latency,%0.3f,ns/op,(%d iters)\n", ms * 1e6 / iters, iters);
  (void)sink;
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  Runtime rt;
  std::unordered_map<std::uint64_t, BufferHandle> handles;

  // The buffer a command names, or null after saying what is wrong.
  auto find_handle = [&](const std::string& tok) -> BufferHandle* {
    auto idlo = parse_number(tok);
    if (!idlo) { std::printf("invalid id: %s\n", tok.c_str()); return nullptr; }
    auto it = handles.find(*idlo);
    if (it == handles.end()) { std::printf("no handle id=%s\n", tok.c_str()); return nullptr; }
    return &it->second;
  };

  // Runs one command.  False means that it failed, which becomes the exit code
  // when the command came from the command line.
  auto handle_cmd = [&](std::vector<std::string> toks, bool& alive) -> bool {
    if (toks.empty()) return true;
    const std::string cmd = toks[0];
    // Options may stand anywhere after the command; an unknown one is an error.
    bool json = false, nopool = false;
    std::vector<std::string> args;
    for (std::size_t i = 1; i < toks.size(); ++i) {
      if (toks[i] == "--json" && cmd == "stats") json = true;
      else if (toks[i] == "--nopool" && cmd == "alloc") nopool = true;
      else if (toks[i].rfind("--", 0) == 0) { std::printf("unknown option for %s: %s\n", cmd.c_str(), toks[i].c_str()); return false; }
      else args.push_back(toks[i]);
    }
    auto arguments = [&](std::size_t least, std::size_t most, const char* usage) {
      if (args.size() >= least && args.size() <= most) return true;
      std::printf("usage: %s\n", usage);
      return false;
    };
    auto failed = [&](const std::string& why) { std::printf("%s failed: %s\n", cmd.c_str(), why.c_str()); return false; };

    if (cmd == "help") {
      std::printf("commands: info backends devices domains stats pools alloc <size> [domain] [--nopool] free <idlo> inspect <idlo> verify <idlo> migrate <idlo> <domain> selftest benchmark stats --json quit\n");
      std::printf("domains: host pinned device shared file\n");
    } else if (cmd == "info") {
      if (!arguments(0, 0, "info")) return false;
      std::printf("unified-buffer %s\n", unified_buffer::version_string());
      auto s = rt.stats(); if (!s.ok()) return failed(s.message());
      std::printf("active_buffers=%llu\n", (unsigned long long)s.value().active_buffers);
    } else if (cmd == "backends") {
      if (!arguments(0, 0, "backends")) return false;
      auto b = rt.backends(); if (!b.ok()) return failed(b.message());
      for (auto& x : b.value()) std::printf("  %s enabled=%d\n", std::string(to_string(x.id)).c_str(), (int)x.enabled);
    } else if (cmd == "devices") {
      if (!arguments(0, 0, "devices")) return false;
      auto d = rt.devices(); if (!d.ok()) return failed(d.message());
      for (auto& x : d.value()) std::printf("  %s[%d] name=%s total=%llu free=%llu cc=%d.%d avail=%d\n", std::string(to_string(x.backend)).c_str(), x.index, x.name.c_str(), (unsigned long long)x.total_memory, (unsigned long long)x.free_memory, x.compute_major, x.compute_minor, (int)x.available);
    } else if (cmd == "domains") {
      if (!arguments(0, 0, "domains")) return false;
      auto d = rt.domains(); if (!d.ok()) return failed(d.message());
      for (auto& x : d.value()) print_domain_info(x);
    } else if (cmd == "stats") {
      if (!arguments(0, 0, "stats [--json]")) return false;
      auto s = rt.stats(); if (!s.ok()) return failed(s.message());
      if (json) print_stats_json(s.value()); else print_stats(s.value());
    } else if (cmd == "pools") {
      if (!arguments(0, 0, "pools")) return false;
      auto s = rt.stats(); if (!s.ok()) return failed(s.message());
      std::printf("pooled_bytes=%llu idle_pooled_bytes=%llu pool_hits=%llu pool_misses=%llu evictions=%llu\n", (unsigned long long)s.value().pooled_bytes, (unsigned long long)s.value().idle_pooled_bytes, (unsigned long long)s.value().pool_hits, (unsigned long long)s.value().pool_misses, (unsigned long long)s.value().pool_evictions);
    } else if (cmd == "alloc") {
      if (!arguments(1, 2, "alloc <size> [domain] [--nopool]")) return false;
      AllocationRequest req;
      auto size = parse_number(args[0]);
      if (!size) { std::printf("invalid size: %s\n", args[0].c_str()); return false; }
      auto domain = parse_domain(args.size() > 1 ? args[1] : "host");
      if (!domain) { std::printf("unknown domain: %s\n", args[1].c_str()); return false; }
      req.size = *size;
      req.domain = *domain;
      req.flags.pooled = !nopool;
      if (req.domain == MemoryDomain::DEVICE) { auto dv = rt.devices(); if (dv.ok() && !dv.value().empty()) req.device.index = dv.value()[0].index; }
      auto r = rt.allocate(req);
      if (!r.ok()) return failed(r.message());
      BufferHandle h = std::move(r.value());
      std::uint64_t idlo = h.id().lo;
      handles[idlo] = std::move(h);
      std::printf("allocated id=%llu size=%llu domain=%s\n", (unsigned long long)idlo, (unsigned long long)req.size, std::string(to_string(req.domain)).c_str());
    } else if (cmd == "free") {
      if (!arguments(1, 1, "free <idlo>")) return false;
      auto* h = find_handle(args[0]); if (!h) return false;
      const std::uint64_t idlo = h->id().lo;
      auto r = h->release();
      handles.erase(idlo);
      if (!r.ok()) return failed(r.message());
      std::printf("freed id=%llu\n", (unsigned long long)idlo);
    } else if (cmd == "inspect") {
      if (!arguments(1, 1, "inspect <idlo>")) return false;
      auto* h = find_handle(args[0]); if (!h) return false;
      std::printf("id=%llu gen=%llu domain=%s size=%llu align=%llu state=%s valid=%d\n", (unsigned long long)h->id().lo, (unsigned long long)h->generation(), std::string(to_string(h->domain())).c_str(), (unsigned long long)h->size(), (unsigned long long)h->alignment(), std::string(to_string(h->state())).c_str(), (int)h->valid());
    } else if (cmd == "verify") {
      if (!arguments(1, 1, "verify <idlo>")) return false;
      auto* h = find_handle(args[0]); if (!h) return false;
      auto v = h->verify();
      std::printf("verify id=%llu: %s\n", (unsigned long long)h->id().lo, v.ok() ? "PASS" : v.message().c_str());
      return v.ok();
    } else if (cmd == "migrate") {
      if (!arguments(2, 2, "migrate <idlo> <domain>")) return false;
      auto* h = find_handle(args[0]); if (!h) return false;
      auto target = parse_domain(args[1]);
      if (!target) { std::printf("unknown domain: %s\n", args[1].c_str()); return false; }
      auto m = rt.migrate(*h, *target);
      if (!m.ok()) return failed(m.message());
      *h = std::move(m.value());
      std::printf("migrated id=%llu -> %s new_gen=%llu\n", (unsigned long long)h->id().lo, std::string(to_string(*target)).c_str(), (unsigned long long)h->generation());
    } else if (cmd == "selftest") {
      return arguments(0, 0, "selftest") && selftest(rt);
    } else if (cmd == "benchmark") {
      return arguments(0, 0, "benchmark") && benchmark(rt);
    } else if (cmd == "quit" || cmd == "exit") {
      alive = false;
    } else {
      std::printf("unknown command: %s (try help)\n", cmd.c_str());
      return false;
    }
    return true;
  };

  bool alive = true;
  if (argc >= 2) {
    std::vector<std::string> toks(argv + 1, argv + argc);
    // "--json stats" is the same as "stats --json".
    if (toks.size() == 2 && toks[0] == "--json" && toks[1] == "stats") std::swap(toks[0], toks[1]);
    return handle_cmd(std::move(toks), alive) ? 0 : 1;
  }

  // Interactive mode.
  std::printf("unified-buffer %s interactive shell.  Type 'help' for commands, 'quit' to exit.\n", unified_buffer::version_string());
  std::string line;
  while (alive && std::getline(std::cin, line)) handle_cmd(split(line), alive);
  if (!alive) std::printf("bye\n");
  return 0;
}
