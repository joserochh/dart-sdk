// Copyright (c) 2026, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.
//
// Opt-in support for VM-service-based state-preserving reload
// ("reloadSources"), on top of the Engine's normally create_group-less
// Dart_Initialize path. Disabled by default - DartEngine_EnableReloadService
// must be called before the first isolate is created. See
// DART_SIMICS_ARCHITECTURE.md / DART_VM_EMBEDDING_GUIDE.md (dart workspace
// root) for the embedder-side usage of this (Simics command + pseudo-
// attribute) and the Phase 0 spike that proved this design out.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <queue>
#include <thread>

#include "include/dart_api.h"
#include "include/dart_embedder_api.h"
#include "include/dart_engine.h"

// Generated data symbols (runtime/bin/BUILD.gn's platform_dill_linkable /
// kernel_service_dill_linkable) - already linked into both the shared and
// static engine libraries.
extern "C" {
extern const uint8_t kPlatformDill[];
extern intptr_t kPlatformDillSize;
extern const uint8_t kKernelServiceDill[];
extern intptr_t kKernelServiceDillSize;
}

namespace dart {
namespace engine {

namespace {

std::atomic<bool> g_reload_service_enabled{false};

// Background message pump for isolates with no dedicated scheduler (i.e.
// every regular isolate created via DartEngine_CreateIsolate once the
// reload service is enabled). Required: without pumping an isolate's
// messages, a vm-service RPC targeting it (e.g. reloadSources) never gets
// dispatched - confirmed via the Phase 0 spike. Must NOT be used for the
// vm-service/kernel-service isolates themselves - they run their own
// internal pump, and scheduling them here crashes the VM ("already
// scheduled on mutator thread").
std::mutex g_pump_mutex;
std::condition_variable g_pump_cv;
std::queue<Dart_Isolate> g_pump_queue;
bool g_pump_running = false;
std::thread* g_pump_thread = nullptr;

void PumpThreadMain() {
  for (;;) {
    Dart_Isolate isolate = nullptr;
    {
      std::unique_lock<std::mutex> lock(g_pump_mutex);
      g_pump_cv.wait_for(lock, std::chrono::milliseconds(20), [] {
        return !g_pump_queue.empty() || !g_pump_running;
      });
      if (!g_pump_running && g_pump_queue.empty()) {
        return;
      }
      if (!g_pump_queue.empty()) {
        isolate = g_pump_queue.front();
        g_pump_queue.pop();
      }
    }
    if (isolate != nullptr) {
      DartEngine_HandleMessage(isolate);
    }
  }
}

void ScheduleMessage(Dart_Isolate isolate, void* context) {
  std::lock_guard<std::mutex> lock(g_pump_mutex);
  g_pump_queue.push(isolate);
  g_pump_cv.notify_one();
}

Dart_Isolate ReloadServiceCreateGroupCallback(const char* script_uri,
                                              const char* main,
                                              const char* package_root,
                                              const char* package_config,
                                              Dart_IsolateFlags* flags,
                                              void* isolate_data,
                                              char** error) {
  dart::embedder::IsolateCreationData data;
  data.script_uri = script_uri;
  data.main = main;
  data.flags = flags;
  data.isolate_group_data = nullptr;
  data.isolate_data = nullptr;

  if (strcmp(script_uri, DART_KERNEL_ISOLATE_NAME) == 0) {
    return dart::embedder::CreateKernelServiceIsolate(
        data, kKernelServiceDill, kKernelServiceDillSize, error);
  }

  if (strcmp(script_uri, DART_VM_SERVICE_ISOLATE_NAME) != 0) {
    *error = strdup(
        "dart reload service: create_group only supports the vm-service "
        "and kernel-service isolates (no Isolate.spawn support)");
    return nullptr;
  }

  dart::embedder::VmServiceConfiguration config;
  config.ip = "127.0.0.1";
  config.port =
      dart::embedder::VmServiceConfiguration::kDoNotAutoStartHttpServer;
  config.write_service_info_filename = nullptr;
  config.dev_mode = false;
  config.deterministic = false;
  config.disable_auth_codes = true;

  return dart::embedder::CreateVmServiceIsolateFromKernel(
      data, config, kPlatformDill, kPlatformDillSize, error);
}

// Empirically required (not just cleanup hygiene): a detached pump
// thread that is simply left running forever - even fully idle, never
// touching any Dart API - was confirmed (by disabling thread creation
// entirely and re-testing dozens of runs) to cause the whole Simics
// process to hang non-deterministically at exit, presumably racing
// against shared-library teardown while the thread is mid-syscall
// inside libdart_engine_jit_shared.so. Stopping and joining it before
// the process actually exits avoids the race by construction.
void StopPumpThread() {
  {
    std::lock_guard<std::mutex> lock(g_pump_mutex);
    g_pump_running = false;
  }
  g_pump_cv.notify_all();
  if (g_pump_thread != nullptr) {
    g_pump_thread->join();
    delete g_pump_thread;
    g_pump_thread = nullptr;
  }
}

}  // namespace

DART_EXPORT bool DartEngine_EnableReloadService(char** error) {
  if (DartEngine_IsVmInitialized()) {
    *error = strdup(
        "DartEngine_EnableReloadService: too late - the Dart VM is already "
        "initialized (an isolate already exists). Call this before creating "
        "any isolate.");
    return false;
  }
  if (g_reload_service_enabled.exchange(true)) {
    *error = nullptr;
    return true;  // already enabled - idempotent
  }

  DartEngine_SetCreateGroupCallback(ReloadServiceCreateGroupCallback);

  DartEngine_MessageScheduler scheduler;
  scheduler.schedule_callback = ScheduleMessage;
  scheduler.context = nullptr;
  DartEngine_SetDefaultMessageScheduler(scheduler);

  g_pump_running = true;
  g_pump_thread = new std::thread(PumpThreadMain);
  std::atexit(StopPumpThread);

  *error = nullptr;
  return true;
}

DART_EXPORT bool DartEngine_IsReloadServiceEnabled() {
  return g_reload_service_enabled.load();
}

}  // namespace engine
}  // namespace dart
