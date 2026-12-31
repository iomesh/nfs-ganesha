/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * vim:noexpandtab:shiftwidth=8:tabstop=8:
 *
 * Copyright (C) Google Inc., 2022
 * Author: Bjorn Leffler leffler@google.com
 *
 *   This library is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU Lesser General Public License as published
 *   by the Free Software Foundation; either version 3 of the License, or
 *   (at your option) any later version.
 *
 *   This library is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See
 *   the GNU Lesser General Public License for more details.
 *
 *   You should have received a copy of the GNU Lesser General Public License
 *   along with this library; if not, write to the Free Software
 *   Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 */

#include <unistd.h>

#include <array>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>

#include "prometheus/counter.h"
#include "prometheus/exposer.h"
#include "prometheus/family.h"
#include "prometheus/histogram.h"
#include "prometheus/registry.h"

#include "monitoring.h"
#include "nfs_convert.h"
#include "log.h"
#include "client_mgr.h"
#include "export_mgr.h"

#include "monitoring_internal.h"

/*
 * This file contains the C++ monitoring implementation for Ganesha.
 */

// 24 size buckets: 2 bytes to 16 MB as powers of 2.
static const std::initializer_list<double> requestSizeBuckets =
{2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768,
 65536, 131072, 262144, 524288, 1048576, 2097152, 4194304, 8388608, 16777216};

// 36 time buckets: 0.001 ms (1us) to 12 seconds. Sub-10us (0.001/0.0025/0.005) + sub-100us
// (0.01/0.025/0.05) low end for fine-grained latency analysis (e.g. ganesha over a RAM-backed
// FSAL, where per-op processing is single-digit us); the rest is 0.1 ms -> 12 s at 50% increases.
static const std::initializer_list<double> latencyBuckets =
{0.001, 0.0025, 0.005, 0.01, 0.025, 0.05, 0.1, 0.15, 0.225, 0.337, 0.506, 0.759, 1.13, 1.70, 2.56, 3.84, 5.76, 8.64,
 12.9, 19.4, 29.1, 43.7, 65.6, 98.5, 147, 221, 332, 498, 748, 1122, 1683, 2525,
 3787, 5681, 8522, 12783};

static const char kClient[] = "client_ip";
static const char kServer[] = "server_ip";
static const char kExport[] = "export";  // export id in Export Block
static const char kExportName[] = "export_name"; // the path in Export Block
static const char kOperation[] = "operation";
static const char kStatus[] = "status";
static const char kVersion[] = "version";  // NFSv3, NFSv4..

namespace ganesha_monitoring {

class Metrics {
 public:
  Metrics(prometheus::Registry &registry);

  // Counters
  prometheus::Family<prometheus::Counter> &mdcacheCacheHitsTotal;
  prometheus::Family<prometheus::Counter> &mdcacheCacheMissesTotal;
  prometheus::Family<prometheus::Counter> &mdcacheCacheHitsByExportTotal;
  prometheus::Family<prometheus::Counter> &mdcacheCacheMissesByExportTotal;
  prometheus::Family<prometheus::Counter> &rpcsReceivedTotal;
  prometheus::Family<prometheus::Counter> &rpcsCompletedTotal;
  prometheus::Family<prometheus::Counter> &errorsByVersionOperationStatus;

  // Per client metrics.
  // Only track request and throughput rates to reduce memory overhead.
  // NFS request metrics below also generate latency percentiles, etc.
  prometheus::Family<prometheus::Counter> &clientRequestsTotal;
  prometheus::Family<prometheus::Counter> &clientBytesReceivedTotal;
  prometheus::Family<prometheus::Counter> &clientBytesSentTotal;

  // Gauges
  prometheus::Family<prometheus::Gauge> &rpcsInFlight;
  prometheus::Family<prometheus::Gauge> &lastClientUpdate;

  // Per {operation} NFS request metrics.
  prometheus::Family<prometheus::Counter> &requestsTotalByOperation;
  prometheus::Family<prometheus::Counter> &bytesReceivedTotalByOperation;
  prometheus::Family<prometheus::Counter> &bytesSentTotalByOperation;
  prometheus::Family<prometheus::Histogram> &requestSizeByOperation;
  prometheus::Family<prometheus::Histogram> &responseSizeByOperation;
  prometheus::Family<prometheus::Histogram> &latencyByOperation;

  // Per {operation, export_id} NFS request metrics.
  prometheus::Family<prometheus::Counter> &requestsTotalByOperationExport;
  prometheus::Family<prometheus::Counter> &bytesReceivedTotalByOperationExport;
  prometheus::Family<prometheus::Counter> &bytesSentTotalByOperationExport;
  prometheus::Family<prometheus::Histogram> &requestSizeByOperationExport;
  prometheus::Family<prometheus::Histogram> &responseSizeByOperationExport;
  prometheus::Family<prometheus::Histogram> &latencyByOperationExport;
};

Metrics::Metrics(prometheus::Registry &registry) :
  // Counters
  mdcacheCacheHitsTotal(
      prometheus::BuildCounter()
      .Name("mdcache_cache_hits_total")
      .Help("Counter for total cache hits in mdcache.")
      .Register(registry)),
  mdcacheCacheMissesTotal(
      prometheus::BuildCounter()
      .Name("mdcache_cache_misses_total")
      .Help("Counter for total cache misses in mdcache.")
      .Register(registry)),
  mdcacheCacheHitsByExportTotal(
      prometheus::BuildCounter()
      .Name("mdcache_cache_hits_by_export_total")
      .Help("Counter for total cache hits in mdcache, by export.")
      .Register(registry)),
  mdcacheCacheMissesByExportTotal(
      prometheus::BuildCounter()
      .Name("mdcache_cache_misses_by_export_total")
      .Help("Counter for total cache misses in mdcache, by export.")
      .Register(registry)),
  rpcsReceivedTotal(
      prometheus::BuildCounter()
      .Name("rpcs_received_total")
      .Help("Counter for total RPCs received.")
      .Register(registry)),
  rpcsCompletedTotal(
      prometheus::BuildCounter()
      .Name("rpcs_completed_total")
      .Help("Counter for total RPCs completed.")
      .Register(registry)),
  errorsByVersionOperationStatus(
      prometheus::BuildCounter()
      .Name("nfs_errors_total")
      .Help("Error count by version, operation and status.")
      .Register(registry)),

  // Per client metrics.
  clientRequestsTotal(
      prometheus::BuildCounter()
      .Name("client_requests_total")
      .Help("Total requests by client.")
      .Register(registry)),
  clientBytesReceivedTotal(
      prometheus::BuildCounter()
      .Name("client_bytes_received_total")
      .Help("Total request bytes by client.")
      .Register(registry)),
  clientBytesSentTotal(
      prometheus::BuildCounter()
      .Name("client_bytes_sent_total")
      .Help("Total response bytes sent by client.")
      .Register(registry)),

  // Gauges
  rpcsInFlight(
      prometheus::BuildGauge()
      .Name("rpcs_in_flight")
      .Help("Number of NFS requests received or in flight.")
      .Register(registry)),
  lastClientUpdate(
      prometheus::BuildGauge()
      .Name("last_client_update")
      .Help("Last update timestamp, per client.")
      .Register(registry)),

  // Per {operation} NFS request metrics.
  requestsTotalByOperation(
      prometheus::BuildCounter()
      .Name("nfs_requests_total")
      .Help("Total requests.")
      .Register(registry)),
  bytesReceivedTotalByOperation(
      prometheus::BuildCounter()
      .Name("nfs_bytes_received_total")
      .Help("Total request bytes.")
      .Register(registry)),
  bytesSentTotalByOperation(
      prometheus::BuildCounter()
      .Name("nfs_bytes_sent_total")
      .Help("Total response bytes.")
      .Register(registry)),
  requestSizeByOperation(
      prometheus::BuildHistogram()
      .Name("nfs_request_size_bytes")
      .Help("Request size in bytes.")
      .Register(registry)),
  responseSizeByOperation(
      prometheus::BuildHistogram()
      .Name("nfs_response_size_bytes")
      .Help("Response size in bytes.")
      .Register(registry)),
  latencyByOperation(
      prometheus::BuildHistogram()
      .Name("nfs_latency_ms")
      .Help("Request latency in ms.")
      .Register(registry)),

  // Per {operation, export_id} NFS request metrics.
  requestsTotalByOperationExport(
      prometheus::BuildCounter()
      .Name("nfs_requests_by_export_total")
      .Help("Total requests by export.")
      .Register(registry)),
  bytesReceivedTotalByOperationExport(
      prometheus::BuildCounter()
      .Name("nfs_bytes_received_by_export_total")
      .Help("Total request bytes by export.")
      .Register(registry)),
  bytesSentTotalByOperationExport(
      prometheus::BuildCounter()
      .Name("nfs_bytes_sent_by_export_total")
      .Help("Total response bytes by export.")
      .Register(registry)),
  requestSizeByOperationExport(
      prometheus::BuildHistogram()
      .Name("nfs_request_size_by_export_bytes")
      .Help("Request size by export in bytes.")
      .Register(registry)),
  responseSizeByOperationExport(
      prometheus::BuildHistogram()
      .Name("nfs_response_size_by_export_bytes")
      .Help("Response size by export in bytes.")
      .Register(registry)),
  latencyByOperationExport(
      prometheus::BuildHistogram()
      .Name("nfs_latency_ms_by_export")
      .Help("Request latency by export in ms.")
      .Register(registry)) {
}

static std::unique_ptr<Metrics> metrics;

template<class K, class T=std::string>
class SimpleMap {
    public:
        SimpleMap(std::function<T(const K& k)> get_value) : get_value_(get_value){ }

        T GetOrInsert(const K& k) {
            std::shared_lock rlock(mutex_);
            auto iter = map_.find(k);
            if (iter != map_.end()) {
                return iter->second;
            }
            rlock.unlock();
            std::unique_lock wlock(mutex_);
            iter = map_.find(k);
            if (iter != map_.end()) {
                return iter->second;
            }
            auto v = get_value_(k);
            map_.emplace(k, v);
            return v;
        }

        // @ret whether the key already exists
        bool InsertOrUpdate(const K& k, const T& v) {
          std::unique_lock wlock(mutex_);
          bool exist = map_.find(k) != map_.end();
          map_[k] = v;
          return exist;
        }

    private:
        std::function<T(const K& k)> get_value_;

        std::shared_mutex mutex_;
        std::map<K, T> map_;
};

static std::atomic<uint64_t> exportLabelGeneration{1};

static SimpleMap<export_id_t, std::string> exportLabels([](const export_id_t& export_id){
    std::ostringstream ss;
    ss << "export_id=" << export_id;
    return ss.str();
});

static std::string GetExportLabel(export_id_t export_id) {
  return exportLabels.GetOrInsert(export_id);
}

static SimpleMap<in_addr_t, std::string> ip2str([](const in_addr_t& ip_addr){
  struct in_addr s_addr;
  s_addr.s_addr = htonl(ip_addr);
  char addr_str[INET_ADDRSTRLEN];
  const char *ip_str = inet_ntop(AF_INET, &s_addr, addr_str, INET_ADDRSTRLEN);
  if (unlikely(ip_str == NULL))
    return std::string("<unknown>");
  return std::string(ip_str);
});

std::unique_ptr<prometheus::Exposer> exposer;
std::shared_ptr<prometheus::Registry> registry;

static const char *trimIPv6Prefix(const char *input) {
  static constexpr char prefix[] = "::ffff:";
  constexpr size_t prefixSize = sizeof(prefix) - 1;
  return strncmp(input, prefix, prefixSize) == 0 ? input + prefixSize : input;
}

static void toLowerCase(std::string &s) {
  transform(s.begin(), s.end(), s.begin(), ::tolower);
}

// The registry owns each metric for the lifetime of the monitoring subsystem.
// Only registering a new handle requires the owner's mutex.
template<class T, class Create>
static T &GetOrRegister(std::atomic<T *> &slot, std::mutex &registration,
                        Create create) {
  auto *entry = slot.load(std::memory_order_acquire);
  if (entry == nullptr) {
    std::lock_guard<std::mutex> lock(registration);
    entry = slot.load(std::memory_order_relaxed);
    if (entry == nullptr) {
      entry = create();
      slot.store(entry, std::memory_order_release);
    }
  }
  return *entry;
}

template<class T, size_t N>
static void InitSlots(std::array<std::atomic<T *>, N> &slots) {
  for (auto &slot : slots) {
    slot.store(nullptr, std::memory_order_relaxed);
  }
}

// Only the small aggregate handles are owned by the cache, not their metrics.
template<class T, size_t N>
static void DeleteOwnedSlots(std::array<std::atomic<T *>, N> &slots) {
  for (auto &slot : slots) {
    delete slot.load(std::memory_order_relaxed);
  }
}

// Protocol operation numbers are finite. Cache the common, non-client metrics
// per worker, and keep the client/export-specific handles with their owners.
static constexpr size_t nfs3OperationSlots = NFSPROC3_COMMIT + 1;
static constexpr size_t requestOperationSlots = nfs3OperationSlots + NFS4_OP_LAST_ONE;
static constexpr size_t ioOperationSlots = 2;

struct NfsOperationMetrics {
  std::string operation;
  prometheus::Counter *requests = nullptr;
  prometheus::Histogram *latency = nullptr;
  std::map<std::pair<std::string_view, std::string_view>, prometheus::Counter *> errors;
};

static NfsOperationMetrics &GetOperationMetrics(size_t slot, const char *operation) {
  static thread_local std::array<NfsOperationMetrics, requestOperationSlots> cache;
  auto &entry = cache[slot];
  if (entry.requests == nullptr) {
    entry.operation = operation;
    toLowerCase(entry.operation);
    auto *requests = &metrics->requestsTotalByOperation.Add({{kOperation, entry.operation}});
    entry.latency = &metrics->latencyByOperation.Add({{kOperation, entry.operation}}, latencyBuckets);
    entry.requests = requests;
  }
  return entry;
}

struct ClientIoMetrics {
  prometheus::Counter *received;
  prometheus::Counter *sent;
};

using UpdateKey = std::tuple<in_addr_t, export_id_t, std::string, std::string>;
struct UpdateGauge {
  const UpdateKey *key;
  prometheus::Gauge *gauge;
};

struct ClientMetricHandles {
  explicit ClientMetricHandles(const char *address) : label(trimIPv6Prefix(address)) {
    InitSlots(requests);
    InitSlots(io);
  }
  ~ClientMetricHandles() {
    DeleteOwnedSlots(io);
  }
  const std::string label;
  std::mutex registration;
  std::array<std::atomic<prometheus::Counter *>, requestOperationSlots> requests;
  std::array<std::atomic<ClientIoMetrics *>, ioOperationSlots> io;
  std::map<UpdateKey, std::unique_ptr<UpdateGauge>> updates;
  std::atomic<UpdateGauge *> lastUpdate{nullptr};
};

static ClientMetricHandles &GetClientMetrics(struct gsh_client *client) {
  if (client == nullptr) {
    // The NFS statistics callers historically use an empty label for unknown clients.
    static ClientMetricHandles unknown("");
    return unknown;
  }
  return *static_cast<ClientMetricHandles *>(client->monitoring_metrics);
}

static prometheus::Counter &ClientRequestCounter(ClientMetricHandles &client,
                                                 size_t slot,
                                                 const std::string &operation) {
  return GetOrRegister(client.requests[slot], client.registration, [&] {
    return &metrics->clientRequestsTotal.Add({{kClient, client.label},
                                             {kOperation, operation}});
  });
}

static prometheus::Gauge &ClientUpdateGauge(ClientMetricHandles &client,
                                            in_addr_t server, export_id_t exportId,
                                            const char *path, const char *version) {
  auto *cached = client.lastUpdate.load(std::memory_order_acquire);
  if (cached != nullptr && std::get<0>(*cached->key) == server &&
      std::get<1>(*cached->key) == exportId && std::get<2>(*cached->key) == path &&
      std::get<3>(*cached->key) == version) {
    return *cached->gauge;
  }
  std::lock_guard<std::mutex> lock(client.registration);
  UpdateKey key{server, exportId, path, version};
  auto found = client.updates.find(key);
  if (found == client.updates.end()) {
    auto &gauge = metrics->lastClientUpdate.Add({
        {kClient, client.label}, {kServer, ip2str.GetOrInsert(server)},
        {kExport, std::to_string(exportId)}, {kExportName, path}, {kVersion, version}});
    found = client.updates.emplace(std::move(key), std::make_unique<UpdateGauge>()).first;
    found->second->key = &found->first;
    found->second->gauge = &gauge;
  }
  cached = found->second.get();
  client.lastUpdate.store(cached, std::memory_order_release);
  return *cached->gauge;
}

static const char *IoOperation(bool is_write) {
  return is_write ? "write" : "read";
}

static ClientIoMetrics &GetClientIoMetrics(ClientMetricHandles &client, bool is_write) {
  return GetOrRegister(client.io[is_write], client.registration, [&] {
    const prometheus::Labels labels{{kClient, client.label}, {kOperation, IoOperation(is_write)}};
    return new ClientIoMetrics{
        &metrics->clientBytesReceivedTotal.Add(labels),
        &metrics->clientBytesSentTotal.Add(labels)};
  });
}

struct IoMetrics {
  prometheus::Counter *received;
  prometheus::Counter *sent;
  prometheus::Histogram *requestSize;
  prometheus::Histogram *responseSize;
};

static IoMetrics RegisterIoMetrics(bool is_write, const std::string *exportLabel) {
  prometheus::Labels labels{{kOperation, IoOperation(is_write)}};
  if (exportLabel == nullptr) {
    return {&metrics->bytesReceivedTotalByOperation.Add(labels),
            &metrics->bytesSentTotalByOperation.Add(labels),
            &metrics->requestSizeByOperation.Add(labels, requestSizeBuckets),
            &metrics->responseSizeByOperation.Add(labels, requestSizeBuckets)};
  }
  labels.emplace(kExport, *exportLabel);
  return {&metrics->bytesReceivedTotalByOperationExport.Add(labels),
          &metrics->bytesSentTotalByOperationExport.Add(labels),
          &metrics->requestSizeByOperationExport.Add(labels, requestSizeBuckets),
          &metrics->responseSizeByOperationExport.Add(labels, requestSizeBuckets)};
}

static IoMetrics &GetIoMetrics(bool is_write) {
  if (is_write) {
    static IoMetrics write = RegisterIoMetrics(true, nullptr);
    return write;
  }
  static IoMetrics read = RegisterIoMetrics(false, nullptr);
  return read;
}

static void ObserveIo(IoMetrics &handles, size_t bytes_received, size_t bytes_sent,
                      size_t bytes_requested) {
  handles.received->Increment(bytes_received);
  handles.sent->Increment(bytes_sent);
  handles.requestSize->Observe(bytes_requested);
  handles.responseSize->Observe(bytes_sent);
}

// Currently MDCACHE reports getattr and lookup. Give those operations fixed
// slots while still accepting other operation labels through the same API.
class MdcacheMetricHandles {
 public:
  MdcacheMetricHandles() {
    InitSlots(common);
  }

  prometheus::Counter &Get(const char *operation, bool miss,
                           prometheus::Family<prometheus::Counter> &family,
                           const std::string *exportLabel) {
    auto create = [&] {
      if (exportLabel != nullptr) {
        return &family.Add({{kOperation, operation}, {kExport, *exportLabel}});
      }
      return &family.Add({{kOperation, operation}});
    };
    if (strcmp(operation, "getattr") == 0) {
      return GetOrRegister(common[miss], registration, create);
    }
    if (strcmp(operation, "lookup") == 0) {
      return GetOrRegister(common[2 + miss], registration, create);
    }
    std::lock_guard<std::mutex> lock(registration);
    auto key = std::make_pair(std::string(operation), miss);
    auto found = other.find(key);
    if (found == other.end()) {
      found = other.emplace(std::move(key), create()).first;
    }
    return *found->second;
  }

 private:
  std::mutex registration;
  std::array<std::atomic<prometheus::Counter *>, 4> common;
  std::map<std::pair<std::string, bool>, prometheus::Counter *> other;
};

struct ExportOperationMetrics {
  prometheus::Counter *requests;
  prometheus::Histogram *latency;
};

struct ExportLabelMetrics {
  explicit ExportLabelMetrics(std::string value) : label(std::move(value)) {
    InitSlots(operations);
    InitSlots(io);
  }
  ~ExportLabelMetrics() {
    DeleteOwnedSlots(operations);
    DeleteOwnedSlots(io);
  }
  const std::string label;
  std::array<std::atomic<ExportOperationMetrics *>, requestOperationSlots> operations;
  std::array<std::atomic<IoMetrics *>, ioOperationSlots> io;
  MdcacheMetricHandles mdcache;
};

struct ExportMetricHandles {
  std::mutex registration;
  std::map<std::string, std::unique_ptr<ExportLabelMetrics>> labels;
  std::atomic<ExportLabelMetrics *> current{nullptr};
  std::atomic<uint64_t> generation{0};
};

static ExportMetricHandles &GetExportMetrics(struct gsh_export *exp, export_id_t exportId) {
  if (exp != nullptr && exp->export_id == exportId) {
    return *static_cast<ExportMetricHandles *>(exp->monitoring_metrics);
  }
  // A request may carry a FSAL export ID without a matching gsh_export.
  // Keep handles for those IDs in a shared cache instead of registering on each request.
  static SimpleMap<export_id_t, std::shared_ptr<ExportMetricHandles>> fallback(
      [](const export_id_t &) { return std::make_shared<ExportMetricHandles>(); });
  return *fallback.GetOrInsert(exportId);
}

static ExportLabelMetrics &GetExportLabelMetrics(ExportMetricHandles &exportMetrics,
                                                export_id_t exportId) {
  const uint64_t generation = exportLabelGeneration.load(std::memory_order_acquire);
  const uint64_t observed = exportMetrics.generation.load(std::memory_order_acquire);
  auto *label = exportMetrics.current.load(std::memory_order_acquire);
  if (label == nullptr || observed != generation) {
    std::lock_guard<std::mutex> lock(exportMetrics.registration);
    const uint64_t latest = exportLabelGeneration.load(std::memory_order_acquire);
    if (exportMetrics.current.load(std::memory_order_relaxed) == nullptr ||
        exportMetrics.generation.load(std::memory_order_relaxed) != latest) {
      const std::string name = GetExportLabel(exportId);
      auto &entry = exportMetrics.labels[name];
      if (!entry) {
        entry = std::make_unique<ExportLabelMetrics>(name);
      }
      // Older label series remain registered, and in-flight users may still
      // hold their handles. Release the cache entries with the export owner.
      exportMetrics.current.store(entry.get(), std::memory_order_release);
      exportMetrics.generation.store(latest, std::memory_order_release);
    }
    label = exportMetrics.current.load(std::memory_order_relaxed);
  }
  return *label;
}

static ExportOperationMetrics &ExportRequestMetrics(ExportMetricHandles &exportMetrics,
                                                    export_id_t exportId, size_t slot,
                                                    const std::string &operation) {
  auto &label = GetExportLabelMetrics(exportMetrics, exportId);
  return GetOrRegister(label.operations[slot], exportMetrics.registration, [&] {
    const prometheus::Labels labels{{kOperation, operation}, {kExport, label.label}};
    return new ExportOperationMetrics{
        &metrics->requestsTotalByOperationExport.Add(labels),
        &metrics->latencyByOperationExport.Add(labels, latencyBuckets)};
  });
}

static IoMetrics &GetExportIoMetrics(ExportMetricHandles &exportMetrics, export_id_t exportId,
                                    bool is_write) {
  auto &label = GetExportLabelMetrics(exportMetrics, exportId);
  return GetOrRegister(label.io[is_write], exportMetrics.registration, [&] {
    return new IoMetrics(RegisterIoMetrics(is_write, &label.label));
  });
}

static void RecordMdcacheMetrics(const char *operation, export_id_t export_id,
                                 struct gsh_export *exp, bool miss) {
  static MdcacheMetricHandles total;
  auto &family = miss ? metrics->mdcacheCacheMissesTotal : metrics->mdcacheCacheHitsTotal;
  total.Get(operation, miss, family, nullptr).Increment();
  if (export_id != 0) {
    auto &exportMetrics = GetExportMetrics(exp, export_id);
    auto &label = GetExportLabelMetrics(exportMetrics, export_id);
    auto &byExport = miss ? metrics->mdcacheCacheMissesByExportTotal : metrics->mdcacheCacheHitsByExportTotal;
    label.mdcache.Get(operation, miss, byExport, &label.label).Increment();
  }
}

static void observeNfsRequest(size_t slot, const char *operation,
                              const nsecs_elapsed_t request_time,
                              const char *version, const char *statusLabel,
                              export_id_t export_id, const char *fullpath,
                              in_addr_t service_ip, struct gsh_client *client,
                              struct gsh_export *exp) {
  const double latency_ms = static_cast<double>(request_time) / NS_PER_MSEC;
  auto &operationMetrics = GetOperationMetrics(slot, operation);
  auto &clientMetrics = GetClientMetrics(client);
  ClientRequestCounter(clientMetrics, slot, operationMetrics.operation).Increment();
  if (export_id != 0 && fullpath != nullptr && strlen(fullpath) > 1) {
    const int64_t epoch = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    ClientUpdateGauge(clientMetrics, service_ip, export_id, fullpath + 1, version).Set(epoch);
  }

  auto key = std::make_pair(std::string_view(version), std::string_view(statusLabel));
  auto found = operationMetrics.errors.find(key);
  if (found == operationMetrics.errors.end()) {
    auto &counter = metrics->errorsByVersionOperationStatus.Add(
        {{kVersion, version}, {kOperation, operationMetrics.operation}, {kStatus, statusLabel}});
    found = operationMetrics.errors.emplace(key, &counter).first;
  }
  found->second->Increment();
  operationMetrics.requests->Increment();
  operationMetrics.latency->Observe(latency_ms);
  if (export_id != 0) {
    auto &exportMetrics = GetExportMetrics(exp, export_id);
    auto &handles = ExportRequestMetrics(exportMetrics, export_id, slot, operationMetrics.operation);
    handles.requests->Increment();
    handles.latency->Observe(latency_ms);
  }
}

/*
 * Functions used from NFS Ganesha below.
 */

extern "C" {

void monitoring_client_metrics_init(struct gsh_client *client) {
  client->monitoring_metrics = new ClientMetricHandles(client->hostaddr_str);
}

void monitoring_client_metrics_release(struct gsh_client *client) {
  delete static_cast<ClientMetricHandles *>(client->monitoring_metrics);
  client->monitoring_metrics = nullptr;
}

void monitoring_export_metrics_init(struct gsh_export *exp) {
  exp->monitoring_metrics = new ExportMetricHandles;
}

void monitoring_export_metrics_release(struct gsh_export *exp) {
  delete static_cast<ExportMetricHandles *>(exp->monitoring_metrics);
  exp->monitoring_metrics = nullptr;
}

void monitoring_register_export_label(const export_id_t export_id,
                                      const char *label) {
  exportLabels.InsertOrUpdate(export_id, std::string(label));
  exportLabelGeneration.fetch_add(1, std::memory_order_release);
}

void monitoring_init(const uint16_t port) {
  static bool initialised;
  if (initialised)
    return;
  std::ostringstream ss;
  ss << "0.0.0.0:" << port;
  std::string hostPort = ss.str();
  LogEvent(COMPONENT_INIT, "Init monitoring at %s", hostPort.c_str());
  exposer.reset(new prometheus::Exposer(hostPort));
  registry = std::make_shared<prometheus::Registry>();
  exposer->RegisterCollectable(registry);
  metrics.reset(new Metrics(*registry));
  initialised = true;
}

void monitoring_nfs3_request(const uint32_t proc,
                             const nsecs_elapsed_t request_time,
                             const enum nfs_req_result result,
                             const nfsstat3 status,
                             const export_id_t export_id,
                             const char *fullpath,
                             const in_addr_t service_ip,
                             struct gsh_client *client,
                             struct gsh_export *exp) {
  const char *version = "NFSv3";
  const char *operation = nfsproc3_to_str(proc);
  const char *statusLabel = result == NFS_REQ_OK ?
    nfsstat3_to_str(status) :
    nfs_req_result_to_str(result);

  const size_t slot = proc <= NFSPROC3_COMMIT ? proc : 0;
  observeNfsRequest(slot, operation, request_time, version, statusLabel, export_id,
                    fullpath, service_ip, client, exp);
}

static const char *nfsversion4_to_str(uint32_t minorversion) {
  switch (minorversion) {
    case 0:
      return "NFSv4";
    case 1:
      return "NFSv4.1";
    case 2:
      return "NFSv4.2";
    default:
      return "NFSv4.3+";
  }
}

void monitoring_nfs4_request(const uint32_t op,
                             const uint32_t minor_version,
                             const nsecs_elapsed_t request_time,
                             const nfsstat4 status,
                             const export_id_t export_id,
                             const char *fullpath,
                             const in_addr_t service_ip,
                             struct gsh_client *client,
                             struct gsh_export *exp) {
  const char *operation = nfsop4_to_str(op);
  const char *version = nfsversion4_to_str(minor_version);
  const char *statusLabel = nfsstat4_to_str(status);
  const size_t slot = nfs3OperationSlots + (op < NFS4_OP_LAST_ONE ? op : 0);
  observeNfsRequest(slot, operation, request_time, version, statusLabel, export_id,
                    fullpath, service_ip, client, exp);
}

void monitoring_nfs_io(const size_t bytes_requested,
                       const size_t bytes_transferred,
                       const bool success,
                       const bool is_write,
                       const export_id_t export_id,
                       struct gsh_client *client,
                       struct gsh_export *exp) {
  const size_t bytes_received = (is_write ? 0 : bytes_transferred);
  const size_t bytes_sent = (is_write ? bytes_transferred : 0);
  auto &clientIo = GetClientIoMetrics(GetClientMetrics(client), is_write);
  clientIo.received->Increment(bytes_received);
  clientIo.sent->Increment(bytes_sent);

  ObserveIo(GetIoMetrics(is_write), bytes_received, bytes_sent, bytes_requested);

  // Ignore export id 0. It's never used for actual exports, but can happen
  // during the setup phase, or when the export id is unknown.
  if (export_id != 0) {
    auto &exportMetrics = GetExportMetrics(exp, export_id);
    ObserveIo(GetExportIoMetrics(exportMetrics, export_id, is_write),
              bytes_received, bytes_sent, bytes_requested);
  }
}

void monitoring_mdcache_cache_hit(const char *operation,
                                  const export_id_t export_id,
                                  struct gsh_export *exp) {
  RecordMdcacheMetrics(operation, export_id, exp, false);
}

void monitoring_mdcache_cache_miss(const char *operation,
                                   const export_id_t export_id,
                                   struct gsh_export *exp) {
  RecordMdcacheMetrics(operation, export_id, exp, true);
}

void monitoring_rpc_received() {
  static auto &counter = metrics->rpcsReceivedTotal.Add({});
  counter.Increment();
}

void monitoring_rpc_completed() {
  static auto &counter = metrics->rpcsCompletedTotal.Add({});
  counter.Increment();
}

void monitoring_rpcs_in_flight(const uint64_t value) {
  static auto &gauge = metrics->rpcsInFlight.Add({});
  gauge.Set(value);
}

void monitoring_service_ip_rpcs_in_flight(const in_addr_t service_ipaddr,
					  const uint64_t value) {
  static SimpleMap<in_addr_t, prometheus::Gauge *> gauges([](const in_addr_t &address) {
    return &metrics->rpcsInFlight.Add({{kServer, ip2str.GetOrInsert(address)}});
  });
  static thread_local in_addr_t cachedAddress = 0;
  static thread_local prometheus::Gauge *gauge = nullptr;
  if (gauge == nullptr || cachedAddress != service_ipaddr) {
    gauge = gauges.GetOrInsert(service_ipaddr);
    cachedAddress = service_ipaddr;
  }
  gauge->Set(value);
}

}  // extern "C"

}  // namespace ganesha_monitoring
