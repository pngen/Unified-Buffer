#pragma once
#include "unified_buffer/backends/domain.hpp"
#include "unified_buffer/backends/host_backend.hpp"
#include "unified_buffer/backends/cuda_backend.hpp"
#include "unified_buffer/core/identity.hpp"
#include "unified_buffer/core/types.hpp"
#include "unified_buffer/config.hpp"
#include "unified_buffer/core/result.hpp"
#include "unified_buffer/core/checked_math.hpp"
#include "unified_buffer/core/integrity.hpp"
#include "unified_buffer/export.hpp"
#include "unified_buffer/telemetry.hpp"
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace unified_buffer {
struct AllocationRequest;
struct ExternalMemoryDesc;
class Runtime;
class BufferHandle;

namespace internal {

class RuntimeImpl;

// Buffer metadata record.
struct Record {
  BufferId id;
  BufferGeneration generation = 0;
  NamespaceId ns = kDefaultNamespace;
  MemoryDomain domain = MemoryDomain::HOST;
  BackendId backend = BackendId::HOST_MALLOC;
  DeviceId device;
  std::uint64_t size = 0;
  std::uint64_t committed = 0;
  std::uint64_t alignment = 0;
  AllocationFlags flags;
  AccessMode access = AccessMode::READ_WRITE;
  bool pool_eligible = false;
  Ownership ownership = Ownership::RUNTIME;
  BufferState state = BufferState::DECLARED;
  NativeAllocation backing;
  bool pooled = false;
  bool exported = false;
  int map_count = 0;
  // Whether the backing's bytes are charged to (ns, domain), and whether the
  // buffer holds a namespace allocation-count slot.  External and imported
  // buffers are not charged; finalization gives back only what was taken.
  bool accounted = false;
  bool counted = false;
  std::uint64_t created_epoch = 0;
  std::string label;
  std::uint32_t meta_crc = 0;
  // The request's own zeroing policy, if it named one (else the namespace's).
  std::optional<ZeroingPolicy> zeroing;
};

// Per-buffer mutable metadata.  `mtx` serializes mutation of a single buffer.
// `refs` counts every external reference (BufferHandle holders plus active
// leases/maps/exports); the buffer is finalized once when refs -> 0.
struct Control : std::enable_shared_from_this<Control> {
  std::shared_ptr<RuntimeImpl> rt;
  std::mutex mtx;
  Record rec;
  std::atomic<int> refs{0};
  std::atomic<bool> finalized{false};
  int read_leases = 0;
  int write_leases = 0;
  int exclusive_leases = 0;
  int view_count = 0;
  bool pool_eligible = false;
};

// A pooled NativeAllocation awaiting reuse.
struct PoolSlot {
  NativeAllocation backing;
  BufferId original_id;
  NamespaceId last_owner;
  bool zeroed = false;
};

// Pool key: compatibility dimensions.
struct PoolKey {
  MemoryDomain domain;
  BackendId backend;
  DeviceId device;
  std::uint64_t size_class;
  std::uint64_t alignment;
  bool exportable;
  bool operator==(const PoolKey& o) const noexcept {
    return domain == o.domain && backend == o.backend && device == o.device &&
           size_class == o.size_class && alignment == o.alignment &&
           exportable == o.exportable;
  }
};

struct PoolKeyHash {
  std::size_t operator()(const PoolKey& k) const noexcept {
    std::size_t h = std::hash<int>{}(static_cast<int>(k.domain));
    h = h * 31 + std::hash<int>{}(static_cast<int>(k.backend));
    h = h * 31 + std::hash<int>{}(k.device.index);
    h = h * 31 + std::hash<int>{}(static_cast<int>(k.device.backend));
    h = h * 31 + std::hash<std::uint64_t>{}(k.size_class);
    h = h * 31 + std::hash<std::uint64_t>{}(k.alignment);
    h = h * 31 + std::hash<int>{}(k.exportable ? 1 : 0);
    return h;
  }
};

std::uint64_t now_epoch_ms();
std::uint32_t meta_crc_of(const Record& r);
// `dst_device` / `src_device` name the CUDA device that holds each side, or
// kHostSide for memory the CPU addresses.
inline constexpr int kHostSide = -1;
Status copy_memory(void* dst, const void* src, std::uint64_t len, int dst_device, int src_device);
// The device argument of copy_memory for a buffer's own side.
inline int copy_side(const Record& r) {
  if (r.domain != MemoryDomain::DEVICE) return kHostSide;
  return r.device.index >= 0 ? r.device.index : 0;
}


}  // namespace internal

}  // namespace unified_buffer

namespace unified_buffer {
namespace internal {

// The shared implementation of the Runtime.  BufferHandle holds a shared_ptr to
// this so the runtime stays alive (but marked closed after shutdown) while any
// handle exists.
class RuntimeImpl : public std::enable_shared_from_this<RuntimeImpl> {
 public:
  explicit RuntimeImpl(const RuntimeConfig& cfg);
  ~RuntimeImpl();

  Result<Record> allocate_record(const AllocationRequest& req);
  // `gen` is the generation the caller's handle was made for.  It is checked under
  // the buffer's lock, and import and migrate set it to the one the new handle
  // gets: read later, it could already be that of another thread's migration.
  Result<ExportDescriptor> export_descriptor(Control& ctl, BufferGeneration gen);
  Result<std::shared_ptr<Control>> import_descriptor(const ExportDescriptor& desc, NamespaceId ns, const std::string& label, BufferGeneration& gen);
  Result<RuntimeStats> runtime_stats() const;
  Result<std::vector<BackendInfo>> backends_info() const;
  Result<std::vector<DeviceInfo>> devices_info() const;
  Result<std::vector<DomainInfo>> domains_info() const;
  // A control that is registered, wrapped, imported or looked up comes with one
  // reference taken for the handle the caller builds from it.
  std::shared_ptr<Control> register_control(Record rec);
  Result<std::shared_ptr<Control>> wrap_external(const ExternalMemoryDesc& desc);
  Result<std::shared_ptr<Control>> migrate(const std::shared_ptr<Control>& src, BufferGeneration& gen, MemoryDomain target);
  void retain(Control* c);         // the caller already holds a reference
  bool try_retain(Control* c);     // false once the last reference is gone
  void drop_ref(Control* c);
  void finalize(Control* c);
  Status finalize_by_id(BufferId id);
  Result<std::shared_ptr<Control>> lookup(BufferId id, BufferGeneration expect_gen);

  std::optional<PoolSlot> pool_take(const PoolKey& key, NamespaceId owner, std::uint64_t min_committed);
  bool pool_put(PoolKey key, PoolSlot slot);
  Result<std::size_t> pool_size() const;
  Result<std::uint64_t> pool_bytes() const;
  Status pool_trim();
  void pool_trim_to_zero();

  IDomain* domain(MemoryDomain d) const;
  bool domain_enabled(MemoryDomain d) const;
  const Capabilities& domain_caps(MemoryDomain d) const;
  Result<std::uint64_t> capacity_for(MemoryDomain d) const;

  Result<NamespaceId> create_namespace(const NamespaceConfig& cfg);
  std::optional<NamespaceConfig> namespace_info(NamespaceId id) const;
  Status reserve_amount(NamespaceId ns, MemoryDomain d, std::uint64_t bytes);
  Status commit_amount(NamespaceId ns, MemoryDomain d, std::uint64_t bytes);
  void unreserve_amount(NamespaceId ns, MemoryDomain d, std::uint64_t bytes);
  Status checkout_amount(NamespaceId ns, NamespaceId previous_owner, MemoryDomain d, std::uint64_t bytes);
  void release_amount(NamespaceId ns, MemoryDomain d, std::uint64_t bytes, bool pooled);
  void free_accounting(NamespaceId ns, MemoryDomain d, std::uint64_t bytes);
  void release_idle(NamespaceId ns, MemoryDomain d, std::uint64_t bytes);
  Status reserve_count(NamespaceId ns);
  void release_count(NamespaceId ns);

  bool valid_transition(BufferState from, BufferState to);
  Status set_state(Control* ctl, BufferState to);
  Status transition(Control* ctl, BufferState to);

  // A statistics counter: threads count under different locks, or none.
  class Counter {
   public:
    Counter(std::uint64_t v = 0) : v_(v) {}
    Counter(const Counter& o) : v_(o.v_.load(std::memory_order_relaxed)) {}
    Counter& operator=(const Counter& o) { v_.store(o.v_.load(std::memory_order_relaxed), std::memory_order_relaxed); return *this; }
    Counter& operator++() { v_.fetch_add(1, std::memory_order_relaxed); return *this; }
    Counter& operator+=(std::uint64_t n) { v_.fetch_add(n, std::memory_order_relaxed); return *this; }
    operator std::uint64_t() const { return v_.load(std::memory_order_relaxed); }
   private:
    std::atomic<std::uint64_t> v_;
  };
  struct Telemetry {
    Counter active_buffers;
    Counter total_allocations;
    Counter total_frees;
    Counter failed_allocations;
    Counter bytes_requested;
    Counter bytes_committed;
    Counter peak_bytes;
    Counter host_bytes;
    Counter pinned_host_bytes;
    Counter device_bytes;
    Counter shared_host_bytes;
    Counter file_backed_bytes;
    Counter reservations;
    Counter reservation_failures;
    Counter pool_hits;
    Counter pool_misses;
    Counter pool_evictions;
    Counter pooled_bytes;
    Counter idle_pooled_bytes;
    Counter export_count;
    Counter import_count;
    Counter copy_count;
    Counter bytes_copied;
    Counter migration_count;
    Counter zero_count;
    Counter integrity_checks;
    Counter integrity_failures;
    Counter stale_handle_rejections;
    Counter stale_generation_rejections;
    Counter quota_rejections;
    Counter lease_conflicts;
    Counter outstanding_allocations;
    Counter map_count;
    Counter unmap_count;
  };
  Telemetry telemetry() const;
  void note(const char* event, const std::string& detail);
  std::vector<std::pair<std::string, std::string>> decisions() const;

  bool closed() const { return closed_.load(); }
  void shutdown();
  const RuntimeConfig& config() const { return cfg; }
  std::shared_ptr<RuntimeImpl> shared() { return shared_from_this(); }
  Telemetry& counters() { return telem_; }
  void attach_shared_and_file_backends();

 private:
  BufferId next_id();
  std::uint64_t size_class_for(std::uint64_t bytes) const;
  PoolKey make_pool_key(const Record& rec) const;
  std::uint64_t cap_for(MemoryDomain d) const;
  std::uint64_t config_cap(MemoryDomain d) const;
  std::uint64_t domain_quota(NamespaceId ns, MemoryDomain d) const;
  void uncommit(NamespaceId ns, MemoryDomain d, std::uint64_t bytes);
  ZeroingPolicy zeroing_for(const Record& rec) const;
  Status validate_request(const AllocationRequest& req, std::uint64_t& alignment, std::uint64_t& class_size);

  RuntimeConfig cfg;
  std::atomic<bool> closed_{false};
  mutable std::shared_mutex registry_mtx_;
  std::unordered_map<BufferId, std::shared_ptr<Control>> registry_;
  mutable std::mutex pool_mtx_;
  std::unordered_map<PoolKey, std::deque<PoolSlot>, PoolKeyHash> pool_;
  std::uint64_t pool_idle_bytes_ = 0;
  std::uint64_t pool_object_count_ = 0;
  std::unique_ptr<HostDomain> host_;
  std::unique_ptr<IDomain> cuda_device_;
  std::unique_ptr<IDomain> cuda_pinned_;
  std::unique_ptr<IDomain> shared_;
  std::unique_ptr<IDomain> file_;
  mutable std::mutex ns_mtx_;
  std::unordered_map<NamespaceId, NamespaceConfig> nss_;
  std::unordered_map<NamespaceId, std::unordered_map<MemoryDomain, std::uint64_t>> ns_committed_;
  std::unordered_map<NamespaceId, std::unordered_map<MemoryDomain, std::uint64_t>> ns_reserved_;
  std::unordered_map<NamespaceId, std::unordered_map<MemoryDomain, std::uint64_t>> ns_allocated_;
  std::unordered_map<NamespaceId, std::uint64_t> ns_allocs_;
  std::atomic<std::uint64_t> id_counter_{0};
  std::uint64_t id_seed_ = 0;
  std::uint64_t epoch_ = 0;
  std::uint64_t total_committed_ = 0;  // over all namespaces and domains; ns_mtx_
  std::uint64_t peak_committed_ = 0;   // its highest value; ns_mtx_
  Telemetry telem_;
  std::deque<std::pair<std::string, std::string>> dec_;
  mutable std::mutex dec_mtx_;
  int device_cuda_ = -1;
};

}  // namespace internal
}  // namespace unified_buffer