# MISRA Deviation Ledger

PM-Miner code should avoid dynamic allocation in firmware runtime paths. This
ledger records approved deviations so new heap-backed paths do not stay silent.

New deviations require an explicit review note and approval before merge. When
touching runtime firmware, prefer fixed-size storage, static FreeRTOS
primitives, static tasks/timers, and bounded caller-owned buffers.

## Current Heap-Backed Runtime Deviations

### Mode-scoped task stack

`timezone_svc` (16,384 bytes) gets its stack from caps-allocated storage through
`PMHelpers::createTaskWithDomain()` at the first network-up event, instead of a static
`INTERNAL_STACK_BSS_ATTR` array.

**Why:** a static array reserves its stack for the whole run. The task cannot function during SoftAP
provisioning, where no internet is reachable, and its internal DRAM is needed there: httpd must be
able to receive a POST body while Bluetooth is up. Deferring the start alone achieves nothing while
the storage is static; the two halves only work together.

**`stratum_recv` is deliberately excluded.** Its 16 KB stack is `CacheSafe`, meaning contiguous
internal DRAM with no PSRAM fallback, and a runtime allocation that lost the race with fragmentation
would leave the miner silently not mining. It keeps its static array;
`components/pool/pool_transport.cpp` carries the reason inline and
`test_pool_tasks_use_internal_static_stacks` enforces it.

**Scope of the deviation:** allocation *timing* only. The stack size remains a compile-time constant,
so worst-case memory use is still known at build time, which is the property the static-allocation
rule exists to protect. No sizing depends on runtime input, and nothing is reallocated or resized.

**Obligations that come with it:**

- a caps-allocated task must exit through `PMHelpers::deleteTaskWithDomain()`
  (`vTaskDeleteWithCaps`), never plain `vTaskDelete`, or the stack leaks;
- creation can fail at runtime: check for `nullptr` and propagate the error rather than continuing
  with a null handle;
- the domain is `CacheSafe` (internal only, no PSRAM fallback): `timezone_svc` reaches
  `ConfigManager::setString()` through `runDetection()` and `persistConfigLocked()`, which writes
  flash. The call graph, not the loop body, decides.

Three more tasks get caps-allocated stacks at runtime through the same `createTaskWithDomain()` /
`createPinnedTaskWithDomain()` path and are not listed as deviations: `tcp_log_mirror`, the mining
result poller (`kMineResultsName`) and the GPIO button task.

## Reserved identifiers for the linker's `--wrap`

`components/wifi/sta_address_hold.cpp` declares and defines `__wrap_esp_netif_action_connected()` and
`__wrap_esp_netif_action_disconnected()` and calls their `__real_` counterparts. Names with a leading
double underscore are reserved for the implementation.

**Why:** the linker's `--wrap` option fixes both prefixes, and wrapping is the method ESP-IDF documents
for changing one of its functions without editing it. The two actions clear the station's address, and
with it every open socket, on a disconnect. The alternative is a copy of ESP-IDF's station handlers,
which would have to follow every ESP-IDF release.

**Scope of the deviation:** these four names, in this one file. Outside a roam the wrappers call the
originals unchanged.

## Current Policy

- Direct `malloc`, `calloc`, `realloc`, `new`, and `delete` remain forbidden by
  `test/test_misra_compliance.py`.
- The audit has no rule for `free` or for the `heap_caps_*` allocators. The one
  direct `free` is `cjsonFreeExternal()` in `main/system_init.cpp`, and
  `heap_caps_malloc` is called only inside
  `components/helpers/memory/heap_caps_helper.h`. Its
  `heapCapsMallocPreferExternal()` callers are the display drivers' frame and push
  buffers, the self-test framebuffer, and the cJSON
  allocation hook, which allocates per HTTP request (`main/system_init.cpp`). None
  of these is listed above as an approved deviation.
- Runtime firmware code must not use heap-backed STL storage/call wrappers:
  `std::vector`, `std::map`, `std::string`, `std::function`, or
  `std::unique_ptr`.
- Runtime firmware code must not create dynamic FreeRTOS primitives/tasks with
  `xSemaphoreCreateMutex`, `xQueueCreate`, `xTaskCreate`, or
  `xEventGroupCreate`.
- Runtime firmware code must not create dynamic ESP timers with
  `esp_timer_create`.
- `std::array` and `std::optional` remain allowed because they do not allocate
  heap storage by themselves.
- ESP-IDF internal allocations inside driver and network stacks are outside
  this ledger unless PM-Miner source explicitly creates them through audited
  runtime APIs.

## Judgement Notes

- **NimBLE (`components/bluetooth`)**: the NimBLE host and controller allocate
  internally (mbufs, GATT registration tables, host task). That is an ESP-IDF
  network stack and therefore outside this ledger under the policy above.
  PM-Miner's own BLE code adds no deviation: the staged configuration is a
  fixed-size struct, the GATT tables are statics, the supervisor task uses
  `xTaskCreateStatic`, and the RESTART command is deferred through a flag rather
  than a dynamically created task. `reinterpret_cast` is likewise avoided —
  the field identity passed to the access callback is the address of a static
  array element, and the advertising name is converted with a two-step
  `static_cast` through `const void *`.

- **mDNS responder (`espressif/mdns` 1.15.1, vendored at
  `components/vendor/mdns` and used by `components/wifi`)**: the component
  allocates internally (server state, action queue, packets, its task stack)
  from PSRAM per `sdkconfig.defaults`. It is an ESP-IDF network stack component
  and therefore outside this ledger under the policy above. It is vendored only
  to carry one upstream-style fix (`VENDORED.md`), and like libsecp256k1 it is
  excluded from the lexical audit through `EXCLUDED_PATH_PARTS`.
  PM-Miner's own mDNS code adds no deviation: the announced hostname is a
  fixed-size member, the TXT items are a stack array the component copies, and
  the rename callback receives `this` through the `void *` context argument and
  converts it back with `static_cast`.

- **Vendored libsecp256k1 (`components/vendor/secp256k1`)**: the Stratum V2
  Noise handshake needs ElligatorSwift key exchange (BIP324) and BIP340 Schnorr
  verification over secp256k1. Both are reimplementation hazards — small
  mistakes in curve arithmetic produce code that appears to work while being
  insecure — so PM-Miner vendors the reference implementation,
  bitcoin-core/secp256k1 v0.6.0, unmodified rather than hand-rolling it on top
  of mbedTLS.

  The tree is excluded from the lexical MISRA audit through
  `EXCLUDED_PATH_PARTS` in `test/test_misra_compliance.py`. Only the modules
  actually used are vendored (`ellswift`, `extrakeys`, `schnorrsig`) along with
  the headers they include; upstream tests, benchmarks and build scaffolding are
  not. The deviation is contained:

  - No runtime heap use. PM-Miner never calls `secp256k1_context_create`; it
    uses `secp256k1_context_static`, which needs no allocation.
  - `USE_EXTERNAL_DEFAULT_CALLBACKS=1`, with the two callbacks implemented in
    `components/pool/sv2/sv2_noise.cpp`, so an upstream illegal-argument path
    logs instead of pulling in `fprintf`/`abort`.
  - `ECMULT_WINDOW_SIZE=8` keeps the precomputed table around 8 KB of flash.

  Updating the vendored copy means replacing the tree at a new upstream tag and
  re-running the host tests; PM-Miner carries no local patches to diverge from.
