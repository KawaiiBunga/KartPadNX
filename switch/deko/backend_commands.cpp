// Native deko3d adapter, part 3: command recording and replay. Encoders and render passes
// record closures; queue submission replays them into the frame's deko3d command buffer, where
// the draw state (bindings, pipeline) is applied. See
// backend_internal.h for the whole adapter.
#include <switch.h>
#include "backend_internal.h"
#include <bit>
#include <set>
#include <cstdlib>
#include <thread>
#include "copy_fsh_dksh.h"
#include "text_vsh_dksh.h"
#ifdef COS_DK_DEBUG_LIB
#include "present_vsh_dksh.h"
#include "probe_fsh_dksh.h"
#include <sys/stat.h>
#endif
extern "C" void kartpad_deko_log_failure_context();
// switch/src/transition_guard.cpp; weak, so builds without the game (renderer tests) link.
extern "C" int kartpad_gpu_transition_guard(void) __attribute__((weak));
extern "C" int kartpad_opt(const char *key, int fallback) __attribute__((weak));

namespace kd {
State state;
#if defined(COS_DK_GPU_CHECKPOINTS) || defined(COS_DK_GPU_FLUSHES)
namespace {
const char *gpuOperation = "<none>";
uint64_t gpuArgs[3]{}, gpuOperationSerial = 0, gpuProgressSerial = 0;
struct OperationRecord {
  const char *name = "<none>";
  uint64_t serial = 0, args[3]{};
};
std::array<OperationRecord, 32> gpuRecent{};
struct ImageCopyRecord {
  uint64_t serial = 0, srcAddress = 0, dstAddress = 0;
  uint32_t srcSize = 0, dstSize = 0, srcFormat = 0, dstFormat = 0;
  uint32_t srcMip = 0, dstMip = 0, srcOrigin[3]{}, dstOrigin[3]{};
  char source[96]{}, destination[96]{};
} gpuImageCopy;
// The bytes snprintf(out, N, "%s", label) writes, without the printf machinery: breadcrumbs
// copy two labels twice for every GPU operation on the frame worker.
template <size_t N> void copy_label(char (&out)[N], const char *label) {
  const size_t n = strnlen(label, N - 1);
  std::memcpy(out, label, n);
  out[n] = '\0';
}
#ifdef COS_DK_GPU_BREADCRUMBS
// Reports write a value and timestamp into permanent, CPU-uncached memory.
// Neither this storage nor its CPU history moves while commands are in flight.
// Reuse requires the old GPU-written serial, rather than a CPU submit count.
#ifdef COS_DK_GPU_HUNT
constexpr size_t kGpuBreadcrumbs = 32768;  // every operation is tracked: ~2 s of racing at ~260 per frame
#else
constexpr size_t kGpuBreadcrumbs = 16384;
#endif
struct Breadcrumb {
  OperationRecord operation{nullptr, 0, {}};
  uint64_t frame = 0, vs = 0, fs = 0, targetAddress = 0, depthAddress = 0;
  uint64_t indexAddress = 0, indexBytes = 0;
  uint32_t width = 0, height = 0;
  char pipeline[96]{}, target[96]{};
  ImageCopyRecord copy;
  bool recorded = false;
};
std::array<Breadcrumb, kGpuBreadcrumbs> gpuBreadcrumbs;
Block gpuReports;
void log_gpu_breadcrumbs();
uint64_t breadcrumb_value(uint64_t serial);
#ifdef COS_DK_GPU_HUNT
// GPU hunt: every operation gets a breadcrumb (not only course transitions), submission is left
// exactly as normal, and a watchdog thread notices within kHuntStallMs when submitted work stops
// completing. It then logs the breadcrumbs around the first operation the GPU never finished:
// the one it hung on. Recording stops on the first stall so the evidence isn't overwritten.
constexpr uint64_t kHuntStallMs = 1500;
std::atomic<uint64_t> huntRecorded{0};   // highest serial with a breadcrumb written into a command buffer
std::atomic<uint64_t> huntSubmitted{0};  // highest serial handed to the queue
std::atomic<bool> huntReported{false};
void (*huntStop)() = nullptr;  // set once the watchdog runs
void start_gpu_hunt() {
  static Thread watchdog;
  static const bool started = [] {
    swdk::dklog("GPU hunt: every GPU operation records a completion marker; stall watchdog %llu ms",
                (unsigned long long)kHuntStallMs);
    // A libnx thread: a std::thread here ended the game with std::terminate() on the console.
    static std::atomic<bool> stop{false};
    auto run = [](void *) {
      uint64_t completed = 0, lastProgressNs = now_ns();
      while (!stop.load(std::memory_order_relaxed)) {
        svcSleepThread(100'000'000);
        const uint64_t submitted = std::min(huntSubmitted.load(std::memory_order_acquire),
                                            huntRecorded.load(std::memory_order_acquire));
        // Contiguous completion: every operation is tracked, so the GPU's progress is the first gap.
        uint64_t scanned = 0;
        while (completed < submitted && breadcrumb_value(completed + 1) == completed + 1 && ++scanned < 1u << 16)
          ++completed;
        const uint64_t now = now_ns();
        if (completed >= submitted || scanned) {
          lastProgressNs = now;
          continue;
        }
        if (now - lastProgressNs < kHuntStallMs * 1'000'000 || huntReported.exchange(true)) continue;
        std::fprintf(stderr, "[gpu-hunt] GPU STOPPED: last completed operation %llu, %llu submitted after it, "
                     "no progress for %llu ms. The hung operation is the first missing one below.\n",
                     (unsigned long long)completed, (unsigned long long)(submitted - completed),
                     (unsigned long long)((now - lastProgressNs) / 1'000'000));
        log_gpu_breadcrumbs();
        std::fflush(stderr);
      }
    };
    if (R_FAILED(threadCreate(&watchdog, run, nullptr, nullptr, 0x10000, 0x2C, -2)) || R_FAILED(threadStart(&watchdog))) {
      swdk::dklog("GPU hunt: watchdog thread could not start; breadcrumbs are still recorded");
    } else {
      huntStop = [] {
        stop.store(true, std::memory_order_relaxed);
        threadWaitForExit(&watchdog);
        threadClose(&watchdog);
      };
    }
    return true;
  }();
  (void)started;
}
#endif
uint64_t breadcrumb_value(uint64_t serial) {
  if (!gpuReports) return 0;
  return reinterpret_cast<volatile const uint64_t *>(gpuReports.cpu)[(serial % kGpuBreadcrumbs) * 2];
}
void breadcrumb_context(Breadcrumb &record) {
  const auto *p = state.pipeline;
  const auto *v = state.target;
  const auto *d = state.depthTarget;
  const auto *t = v ? v->tex : nullptr;
  record.vs = p && p->vs.shader ? p->vs.shader->glslHash : 0;
  record.fs = p && p->fs.shader ? p->fs.shader->glslHash : 0;
  record.targetAddress = t ? dkImageGetGpuAddr(&t->image) : 0;
  record.depthAddress = d ? dkImageGetGpuAddr(&d->tex->image) : 0;
  record.width = t ? t->width : 0; record.height = t ? t->height : 0;
  record.indexAddress = state.index ? state.index->mem.gpu + state.indexOffset : 0;
  record.indexBytes = state.index ? state.index->size - state.indexOffset : 0;
  copy_label(record.pipeline, p ? p->label.c_str() : "<none>");
  copy_label(record.target, t ? t->label.c_str() : "<none>");
}
void breadcrumb_begin() {
  // ReportValue has a 32-bit payload. Stop rather than confuse generations on wrap.
  if (gpuOperationSerial > UINT32_MAX) fatal("GPU breadcrumb serial exhausted");
  auto &record = gpuBreadcrumbs[gpuOperationSerial % kGpuBreadcrumbs];
  if (record.operation.serial &&
      (!record.recorded || breadcrumb_value(record.operation.serial) != record.operation.serial)) {
    log_gpu_breadcrumbs();
    fatal("GPU breadcrumb history full: refusing to overwrite unfinished operation %llu",
          (unsigned long long)record.operation.serial);
  }
  record = {};
  record.operation = {gpuOperation, gpuOperationSerial, {gpuArgs[0], gpuArgs[1], gpuArgs[2]}};
  record.frame = R.frame + 1;
  breadcrumb_context(record);
}
void breadcrumb_end() {
  if (!gpuReports) {
    gpuReports = block_create(kGpuBreadcrumbs * 16, "GPU completion breadcrumbs");
    if (!gpuReports) fatal("Cannot allocate GPU completion breadcrumbs");
    std::memset(gpuReports.cpu, 0, gpuReports.size);
  }
  auto &record = gpuBreadcrumbs[gpuOperationSerial % kGpuBreadcrumbs];
  breadcrumb_context(record);
  if (gpuImageCopy.serial == gpuOperationSerial) record.copy = gpuImageCopy;
  dkCmdBufReportValue(R.cmd, uint32_t(gpuOperationSerial),
                      gpuReports.gpu + (gpuOperationSerial % kGpuBreadcrumbs) * 16);
  record.recorded = true;
#ifdef COS_DK_GPU_HUNT
  start_gpu_hunt();
  huntRecorded.store(gpuOperationSerial, std::memory_order_release);
#endif
  static uint64_t nextSampleFrame = 0;
  if (record.frame >= nextSampleFrame) {
    const uint64_t sample = gpuOperationSerial > 2048 ? gpuOperationSerial - 2048 : 1;
    dklog("GPU progress sample: CPU=%llu sample_serial=%llu GPU_value=%llu",
          (unsigned long long)gpuOperationSerial, (unsigned long long)sample,
          (unsigned long long)breadcrumb_value(sample));
    nextSampleFrame = record.frame + 300;
  }
}
void log_gpu_breadcrumbs() {
  const uint64_t oldest = gpuOperationSerial >= kGpuBreadcrumbs ? gpuOperationSerial - kGpuBreadcrumbs + 1 : 1;
  uint64_t firstPending = 0, lastReported = 0;
  for (uint64_t serial = oldest; serial <= gpuOperationSerial; ++serial) {
    const auto &record = gpuBreadcrumbs[serial % kGpuBreadcrumbs];
    if (record.operation.serial != serial) continue;
    if (record.recorded && breadcrumb_value(serial) == serial)
      lastReported = serial;
    else if (!firstPending)
      firstPending = serial;
  }
  std::fprintf(stderr, "[gpu-progress] CPU=%llu retained_from=%llu last_GPU_report=%llu first_missing=%llu report_addr=0x%llx\n",
      (unsigned long long)gpuOperationSerial, (unsigned long long)oldest,
      (unsigned long long)lastReported, (unsigned long long)firstPending,
      (unsigned long long)gpuReports.gpu);
  const uint64_t focus = firstPending ? firstPending : gpuOperationSerial;
  for (uint64_t serial = std::max(oldest, focus > 8 ? focus - 8 : 1);
       serial <= std::min(gpuOperationSerial, focus + 24); ++serial) {
    const auto &r = gpuBreadcrumbs[serial % kGpuBreadcrumbs];
    const auto &op = r.operation;
    if (op.serial != serial) continue;
    std::fprintf(stderr, "[gpu-breadcrumb] serial=%llu frame=%llu recorded=%u GPU_value=%llu op=%s args=%llu/%llu/%llu pipeline=%s vs=%016llx fs=%016llx target=%s %ux%u addr=0x%llx depth=0x%llx index=0x%llx bytes=%llu\n",
        (unsigned long long)serial, (unsigned long long)r.frame, unsigned(r.recorded),
        (unsigned long long)breadcrumb_value(serial), op.name,
        (unsigned long long)op.args[0], (unsigned long long)op.args[1], (unsigned long long)op.args[2],
        r.pipeline, (unsigned long long)r.vs, (unsigned long long)r.fs, r.target, r.width, r.height,
        (unsigned long long)r.targetAddress, (unsigned long long)r.depthAddress,
        (unsigned long long)r.indexAddress, (unsigned long long)r.indexBytes);
    if (r.copy.serial == serial)
      std::fprintf(stderr, "[gpu-breadcrumb-copy] serial=%llu source=%s addr=0x%llx bytes=%u format=%u mip=%u origin=%u/%u/%u destination=%s addr=0x%llx bytes=%u format=%u mip=%u origin=%u/%u/%u\n",
          (unsigned long long)serial, r.copy.source, (unsigned long long)r.copy.srcAddress, r.copy.srcSize,
          r.copy.srcFormat, r.copy.srcMip, r.copy.srcOrigin[0], r.copy.srcOrigin[1], r.copy.srcOrigin[2],
          r.copy.destination, (unsigned long long)r.copy.dstAddress, r.copy.dstSize,
          r.copy.dstFormat, r.copy.dstMip, r.copy.dstOrigin[0], r.copy.dstOrigin[1], r.copy.dstOrigin[2]);
  }
}
#endif
#ifdef COS_DK_GPU_FLUSHES
uint32_t gpuOperationsPending = 0;
// Outside course transitions, native submission works as without these diagnostics (candidate C,
// docs/RR-PERFORMANCE-2026-10.md): the frame's own submits, no per-operation report and no pass,
// copy or interval flush. Every recorded 2348-0006 timeout came while a course loaded (the first one
// after the menus, or the next one after a race), where the guard below makes each operation
// complete; v9's policy in steady state cost ~80 submits
// and +3-6 ms of recording per present, and the game thread's GX wait rose from 6 to 45-230 ms/s.
// It did not prevent the timeout either (test 6). perf.cfg `gpu_steady_v9 1` restores it everywhere.
bool steady_v9() {
  static const bool on = kartpad_opt && kartpad_opt("gpu_steady_v9", 0) != 0;
  return on;
}
#ifdef COS_DK_GPU_BREADCRUMBS
bool gpuOperationTracked = false;  // this operation's breadcrumb was begun (gpu_operation_begin)
#endif
// Course loads: the guard (switch/src/transition_guard.cpp) is asked at most every 5 ms;
// R.synchronous follows it.
bool synchronous_operation() {
  // The guard is off by default (perf.cfg gpu_guard 0) and then never answers yes: skip the clock read,
  // which cost a fifth of each recorded draw on the frame worker (Eden 4P profile).
  static const bool guardOn = kartpad_opt && kartpad_opt("gpu_guard", 0) != 0;
  if (!guardOn) return R.synchronous;
  static uint64_t nextCheck = 0;
  const uint64_t now = now_ns();
  if (now >= nextCheck) {
    nextCheck = now + 5'000'000;
    const bool synchronous = kartpad_gpu_transition_guard && kartpad_gpu_transition_guard() != 0;
    if (synchronous != R.synchronous)
      dklog(synchronous ? "course transition: each GPU operation completes before the next until a race runs"
                        : "race running: GPU operations asynchronous again");
    R.synchronous = synchronous;
  }
  return R.synchronous;
}
#endif
// perf.cfg gpu_copy_sync 1 (diagnostic): only the copy-engine operations complete before the next one.
// Every recorded hang sits at an EFB snapshot image copy or among texture uploads, both copy-engine
// work; with the guard off (gpu_guard 0) this tells whether that engine's ordering is the cause.
bool copy_engine_sync() {
  static const bool on = kartpad_opt && kartpad_opt("gpu_copy_sync", 0) != 0;
  if (!on) return false;
  for (const char *name : {"image copy", "buffer copy", "buffer to image", "image to buffer", "buffer upload",
                           "texture upload", "buffer clear"})
    if (std::strcmp(gpuOperation, name) == 0) return true;
  return false;
}
}
void gpu_operation_begin(const char *name, uint64_t a, uint64_t b, uint64_t c) {
  static const bool announced = [] {
#ifdef COS_DK_GPU_CHECKPOINTS
    swdk::dklog("GPU checkpoint test v3: native API validation and timed per-operation fences enabled");
#else
#ifdef COS_DK_GPU_BREADCRUMBS
    if (steady_v9())
      swdk::dklog("GPU progress test v9: GPU-written completion history; v8 pass/transfer flush policy; no CPU waits");
    else
      swdk::dklog("GPU submission: native outside course transitions; in them each operation completes, with "
                  "GPU-written completion history (perf.cfg gpu_steady_v9 1: v9 everywhere)");
#else
    swdk::dklog("GPU transition test v8: pass/transfer flushes, at most %u draw operations; CPU waits disabled",
               unsigned(COS_DK_GPU_FLUSH_INTERVAL));
#endif
#endif
    return true;
  }();
  (void)announced;
  gpuOperation = name;
  gpuArgs[0] = a; gpuArgs[1] = b; gpuArgs[2] = c;
  ++gpuOperationSerial;
  gpuRecent[gpuOperationSerial % gpuRecent.size()] = {name, gpuOperationSerial, {a, b, c}};
#ifdef COS_DK_GPU_BREADCRUMBS
  // Steady state records no breadcrumb (its report is a GPU write and flush per operation); slots
  // only ever hold completed transition operations, so breadcrumb_begin's reuse check still holds.
#ifdef COS_DK_GPU_HUNT
  synchronous_operation();   // keep the course-transition policy exactly as in normal builds
  gpuOperationTracked = !huntReported.load(std::memory_order_relaxed);
#else
  gpuOperationTracked = steady_v9() || synchronous_operation();
#endif
  if (gpuOperationTracked) breadcrumb_begin();
#endif
}
void gpu_operation_end(bool flushBoundary) {
#ifdef COS_DK_GPU_BREADCRUMBS
  if (gpuOperationTracked) breadcrumb_end();
#endif
#ifdef COS_DK_GPU_CHECKPOINTS
  (void)flushBoundary;
  DkFence fence{};
  dkCmdBufSignalFence(R.cmd, &fence, true);
  submit_readback("GPU operation checkpoint");
  const DkResult result = dkFenceWait(&fence, 2'000'000'000ll);
  if (result != DkResult_Success) {
    kartpad_deko_log_failure_context();
    fatal("GPU checkpoint stopped after %s: result=%d frame=%llu", gpuOperation, int(result),
          static_cast<unsigned long long>(R.frame + 1));
  }
#else
  if (synchronous_operation() || copy_engine_sync()) {
    // v3's checkpoint without its validation: the operation and everything before it finish now.
    DkFence fence{};
    dkCmdBufSignalFence(R.cmd, &fence, true);
    submit_readback("course transition operation");
    gpuOperationsPending = 0;
    const DkResult result = dkFenceWait(&fence, 2'000'000'000ll);
    if (result != DkResult_Success) {
      kartpad_deko_log_failure_context();
      fatal("GPU operation did not complete during a course transition: %s, result=%d frame=%llu", gpuOperation,
            int(result), static_cast<unsigned long long>(R.frame + 1));
    }
    gpuProgressSerial = gpuOperationSerial;
    return;
  }
  if (!steady_v9()) return;  // native: the frame's submits carry it
  // Diagnostic flush policy only; a small submitted batch can still time out.
  if (++gpuOperationsPending < COS_DK_GPU_FLUSH_INTERVAL && !flushBoundary)
    return;
  submit_readback("asynchronous operation flush");
  gpuOperationsPending = 0;
#endif
  gpuProgressSerial = gpuOperationSerial;
}
void gpu_operation_image_copy(const Tex &source, const Tex &destination,
                              const WGPUTexelCopyTextureInfo &src,
                              const WGPUTexelCopyTextureInfo &dst) {
  gpuImageCopy.serial = gpuOperationSerial;
  gpuImageCopy.srcAddress = dkImageGetGpuAddr(&source.image);
  gpuImageCopy.dstAddress = dkImageGetGpuAddr(&destination.image);
  gpuImageCopy.srcSize = source.mem.size; gpuImageCopy.dstSize = destination.mem.size;
  gpuImageCopy.srcFormat = unsigned(source.format); gpuImageCopy.dstFormat = unsigned(destination.format);
  gpuImageCopy.srcMip = src.mipLevel; gpuImageCopy.dstMip = dst.mipLevel;
  gpuImageCopy.srcOrigin[0] = src.origin.x; gpuImageCopy.srcOrigin[1] = src.origin.y; gpuImageCopy.srcOrigin[2] = src.origin.z;
  gpuImageCopy.dstOrigin[0] = dst.origin.x; gpuImageCopy.dstOrigin[1] = dst.origin.y; gpuImageCopy.dstOrigin[2] = dst.origin.z;
  copy_label(gpuImageCopy.source, source.label.c_str());
  copy_label(gpuImageCopy.destination, destination.label.c_str());
}
#ifdef COS_DK_GPU_HUNT
// Called right after the queue is flushed (device.cpp): everything recorded so far is the GPU's.
void gpu_hunt_flushed() { huntSubmitted.store(huntRecorded.load(std::memory_order_acquire), std::memory_order_release); }
// Quit to launcher (main_switch.cpp) leaves through _Exit, which skips atexit. The launcher then
// loads into this same process, so a thread left running executes unmapped code (crash report
// 2026-11-08 16:10: only "hbl" loaded).
extern "C" void kartpad_deko_stop_threads() {
  if (huntStop) huntStop();
}
#endif
#ifdef COS_DK_GPU_FLUSHES
void gpu_operation_queue_submitted() {
  // Submit the short tail too: a caller can enqueue fewer than the limit and
  // then wait for a map/readback before producing any further GPU operations.
  if (!steady_v9() && !R.synchronous) return;  // native: no tail to flush (see steady_v9)
  std::lock_guard<std::mutex> lock(fence_mutex());
  dkQueueFlush(R.queue);
  gpuOperationsPending = 0;
  gpuProgressSerial = gpuOperationSerial;
}
#endif
void log_gpu_operation_context() {
#ifdef COS_DK_GPU_BREADCRUMBS
  log_gpu_breadcrumbs();
#endif
#ifdef COS_DK_GPU_CHECKPOINTS
  const char *progress = "completed";
#else
  const char *progress = "flushed";
#endif
  std::fprintf(stderr, "[gpu-operation] serial=%llu %s=%llu op=%s args=%llu/%llu/%llu\n",
      (unsigned long long)gpuOperationSerial, progress, (unsigned long long)gpuProgressSerial, gpuOperation,
      (unsigned long long)gpuArgs[0], (unsigned long long)gpuArgs[1], (unsigned long long)gpuArgs[2]);
  const auto &copy = gpuImageCopy;
  std::fprintf(stderr, "[gpu-image-copy] serial=%llu source=%s addr=0x%llx bytes=%u format=%u mip=%u origin=%u/%u/%u destination=%s addr=0x%llx bytes=%u format=%u mip=%u origin=%u/%u/%u\n",
      (unsigned long long)copy.serial, copy.source, (unsigned long long)copy.srcAddress, copy.srcSize,
      copy.srcFormat, copy.srcMip, copy.srcOrigin[0], copy.srcOrigin[1], copy.srcOrigin[2], copy.destination,
      (unsigned long long)copy.dstAddress, copy.dstSize, copy.dstFormat, copy.dstMip,
      copy.dstOrigin[0], copy.dstOrigin[1], copy.dstOrigin[2]);
  for (uint64_t serial = gpuOperationSerial > gpuRecent.size() ? gpuOperationSerial - gpuRecent.size() + 1 : 1;
       serial <= gpuOperationSerial; ++serial) {
    const auto &op = gpuRecent[serial % gpuRecent.size()];
    std::fprintf(stderr, "[gpu-operation-recent] serial=%llu op=%s args=%llu/%llu/%llu\n",
        (unsigned long long)op.serial, op.name, (unsigned long long)op.args[0],
        (unsigned long long)op.args[1], (unsigned long long)op.args[2]);
  }
}
#endif
// The NVIDIA timeouts (2348-0006) were never a GPU hang. The GPU Hunt build (2026-11-11, vanilla 2P
// course load) showed the GPU still completing work, ~4,900 operations behind the CPU: one frame
// recorded ~5,000 small texture uploads, the 2048-entry command ring filled, and libnx's kickoff
// gave up waiting for room. Each full barrier is ~2 ring entries (3 with an upload's fence), so every
// kChunk barriers the work is handed to the GPU with a fence, and the CPU waits for the fence
// kInFlight chunks back: at most ~kChunk * kInFlight * 3 entries outstanding. Ordinary frames stay
// well ahead of that and never wait.
//
// perf.cfg gpu_barrier_dedupe (default 1): a barrier with no GPU work recorded since the previous one in
// the same command list, and no invalidation that one lacked, is left out; the previous barrier already
// orders everything (a pass end followed by the next pass begin, an upload's trailing barrier followed by
// the next upload's leading one). "Work" is every operation WorkStats counts. A list's first barrier is
// always recorded. Skipped barriers still count toward the ring flow control below, which therefore keeps
// its old bound. perf.cfg gpu_l2_trim (default 1): see list_start_barrier (dk.h).
uint64_t work_recorded() {
  const WorkStats &w = g_work;
  return w.draws + w.passes + w.texUploads + w.bufUploads + w.bufToTex + w.texToTex + w.texToBuf + w.bufToBuf;
}
// perf.cfg gpu_light_barriers (default 0): the barriers at render pass begin and end (`light`) wait for
// fragment work only (DkBarrier_Fragments, which still waits for idle and invalidates the texture cache)
// instead of a full barrier, which also syncs the channel's other engines and ends the GPFIFO entry with
// prefetch off. Every copy-engine operation keeps full barriers on both sides, and a light barrier never
// stands in for a full one in the deduplication below.
void barrier(uint32_t extraInvalidations, bool light) {
  static const bool dedupe = !kartpad_opt || kartpad_opt("gpu_barrier_dedupe", 1) != 0;
  static const bool l2Trim = !kartpad_opt || kartpad_opt("gpu_l2_trim", 1) != 0;
  static const bool lightOn = kartpad_opt && kartpad_opt("gpu_light_barriers", 0) != 0;
  static uint64_t lastWork = ~0ull, lastList = ~0ull;
  static uint32_t lastFlags = 0;
  static DkBarrier lastMode = DkBarrier_Full;
  const DkBarrier mode = light && lightOn ? DkBarrier_Fragments : DkBarrier_Full;
  const uint32_t flags =
      DkInvalidateFlags_Image | extraInvalidations | (l2Trim ? 0u : uint32_t(DkInvalidateFlags_L2Cache));
  const uint64_t work = work_recorded(), list = submit_stats().submits;
  const bool sameWindow = work == lastWork && list == lastList;
  if (dedupe && sameWindow && (flags & ~lastFlags) == 0 && mode <= lastMode) {
    ++g_work.barriersSkipped;
  } else {
    lastFlags = sameWindow ? lastFlags | flags : flags;
    lastMode = sameWindow ? std::max(lastMode, mode) : mode;
    lastWork = work;
    lastList = list;
    ++g_work.barriers;
    dkCmdBufBarrier(R.cmd, mode, flags);
  }
  constexpr unsigned kChunk = 96, kInFlight = 6;
  static std::array<DkFence, kInFlight> fences{};
  static std::array<bool, kInFlight> pending{};
  static unsigned barriers = 0, next = 0;
  if (++barriers < kChunk || !R.frameOpen)
    return;
  barriers = 0;
  if (pending[next])
    dkFenceWait(&fences[next], -1);
  dkCmdBufSignalFence(R.cmd, &fences[next], false);
  submit_readback("ring flow control");
  pending[next] = true;
  next = (next + 1) % kInFlight;
}
} // namespace kd

void swdk::list_start_barrier() {
  static const bool l2Trim = !kartpad_opt || kartpad_opt("gpu_l2_trim", 1) != 0;
  if (l2Trim)
    dkCmdBufBarrier(R.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
}

// ---- perf.cfg gpu_timing 1: a GPU timestamp after the barrier that begins each render pass and after
// the one that ends it (both full barriers, so the pass runs alone in between), and one where the frame
// opens. A frame's timestamps are read once a fence recorded at the next frame's open has signalled, so
// the CPU never waits for them; a frame still running when its slot comes round again is dropped.
namespace kd {
namespace {
constexpr uint32_t kTimingSlots = 8, kTimingMarks = 256;  // a course load records ~100 passes a frame
constexpr uint16_t kMarkBegin = 0xFFFF, kMarkFrame = 0xFFFE;
struct TimingSlot {
  DkFence fence{};
  uint64_t frame = 0;
  bool pending = false, drawTimed = false;
  uint32_t marks = 0;
  std::array<uint16_t, kTimingMarks> label{};
};
// perf.cfg gpu_timing 2: one frame in kDrawPeriod also gets a full barrier and a timestamp on both sides of
// every draw, and the 30 s report lists the costliest draws. The barriers inflate those times (rank them,
// don't add them up), so that frame is left out of the pass totals.
constexpr uint32_t kDrawMarks = 2048, kDrawPeriod = 120;
struct DrawInfo {
  uint16_t pass = 0, index = 0;  // pass: timing.ids of its label; index: draw number in the pass
  uint32_t count = 0, instances = 0;
  uint64_t fs = 0;
  bool blend = false, depthWrite = false;
};
struct DrawTotal {
  uint64_t ns = 0, n = 0;
  DrawInfo d;
};
struct DrawTiming {
  Block reports;
  DkFence fence{};
  bool active = false, pending = false;
  std::vector<DrawInfo> info;  // info[i] owns marks 2i and 2i+1
  std::unordered_map<uint64_t, DrawTotal> totals;
  uint64_t frames = 0;
} drawTiming;
struct PassTotal {
  uint64_t ns = 0, count = 0, maxNs = 0;
};
struct Timing {
  Block reports;
  std::array<TimingSlot, kTimingSlots> slots;
  uint32_t current = 0;
  bool active = false;
  std::vector<std::string> names;
  std::unordered_map<std::string, uint16_t> ids;
  std::vector<PassTotal> totals;
  uint64_t frames = 0, dropped = 0, overflow = 0, spanNs = 0, passNs = 0, maxSpanNs = 0;
  // GPU idle between frames: the previous frame's last timestamp to this frame's first.
  uint64_t prevFrame = 0, prevLast = 0, gapNs = 0, gapFrames = 0, maxGapNs = 0;
} timing;
bool timing_enabled() {
  static const bool on = kartpad_opt && kartpad_opt("gpu_timing", 0) != 0;
  return on;
}
uint64_t timing_value(uint32_t slot, uint32_t mark) {
  // A report is 16 bytes: the counter value, then the GPU timestamp in GPU ticks (dkTimestampToNs: x625/384;
  // reports before 2026-12-08 printed raw ticks, 1.63x too small).
  return dkTimestampToNs(
      reinterpret_cast<volatile const uint64_t *>(timing.reports.cpu)[(slot * kTimingMarks + mark) * 2 + 1]);
}
void timing_read(uint32_t index) {
  TimingSlot &s = timing.slots[index];
  if (!s.pending)
    return;
  s.pending = false;
  if (dkFenceWait(&s.fence, 0) != DkResult_Success) {
    ++timing.dropped;
    return;
  }
  if (s.marks < 2 || s.drawTimed)
    return;
  const uint64_t first = timing_value(index, 0), last = timing_value(index, s.marks - 1);
  if (last <= first)
    return;
  if (timing.prevFrame != 0 && s.frame == timing.prevFrame + 1 && first > timing.prevLast) {
    timing.gapNs += first - timing.prevLast;
    timing.maxGapNs = std::max(timing.maxGapNs, first - timing.prevLast);
    ++timing.gapFrames;
  }
  timing.prevFrame = s.frame;
  timing.prevLast = last;
  ++timing.frames;
  timing.spanNs += last - first;
  timing.maxSpanNs = std::max(timing.maxSpanNs, last - first);
  for (uint32_t m = 1; m < s.marks; ++m) {
    if (s.label[m] >= kMarkFrame || s.label[m - 1] != kMarkBegin)
      continue;
    const uint64_t a = timing_value(index, m - 1), b = timing_value(index, m);
    if (b < a)
      continue;
    PassTotal &t = timing.totals[s.label[m]];
    t.ns += b - a;
    t.maxNs = std::max(t.maxNs, b - a);
    ++t.count;
    timing.passNs += b - a;
  }
}
// The timing id of a pass label (kMarkFrame when the table is full).
uint16_t pass_id(const std::string &label) {
  auto it = timing.ids.find(label);
  if (it == timing.ids.end()) {
    if (timing.names.size() >= kMarkFrame)
      return kMarkFrame;
    it = timing.ids.emplace(label, uint16_t(timing.names.size())).first;
    timing.names.push_back(label.empty() ? "(unlabelled)" : label);
    timing.totals.emplace_back();
  }
  return it->second;
}
// `label` null: a pass begins; otherwise the pass with that label ended.
void timing_mark(const std::string *label, uint16_t kind = kMarkBegin) {
  if (!timing.active)
    return;
  TimingSlot &s = timing.slots[timing.current];
  if (s.marks >= kTimingMarks) {
    ++timing.overflow;
    return;
  }
  uint16_t id = kind;
  if (label) {
    id = pass_id(*label);
    if (id == kMarkFrame)
      return;
  }
  s.label[s.marks] = id;
  dkCmdBufReportCounter(R.cmd, DkCounter_Timestamp,
                        timing.reports.gpu + uint64_t(timing.current * kTimingMarks + s.marks) * 16);
  ++s.marks;
}
bool draw_timing_enabled() {
  static const bool on = kartpad_opt && kartpad_opt("gpu_timing", 0) >= 2;
  return on;
}
void draw_mark(uint32_t mark) {
  // Primitives: a 3D wait-for-idle. A full barrier also ends a GPFIFO entry, and ~600 of them a frame,
  // outside barrier()'s ring flow control, filled the command ring (Eden hung at the first sampled frame).
  dkCmdBufBarrier(R.cmd, DkBarrier_Primitives, 0);
  dkCmdBufReportCounter(R.cmd, DkCounter_Timestamp, drawTiming.reports.gpu + uint64_t(mark) * 16);
}
void draw_timing_read() {
  auto &d = drawTiming;
  const auto *v = reinterpret_cast<volatile const uint64_t *>(d.reports.cpu);
  for (size_t i = 0; i < d.info.size(); ++i) {
    const uint64_t a = dkTimestampToNs(v[(2 * i) * 2 + 1]), b = dkTimestampToNs(v[(2 * i + 1) * 2 + 1]);
    if (b < a)
      continue;
    const DrawInfo &info = d.info[i];
    const uint64_t key = (uint64_t(info.pass) << 48) | (uint64_t(info.index) << 32) | uint32_t(info.fs ^ (info.fs >> 32));
    DrawTotal &t = d.totals[key];
    t.ns += b - a;
    ++t.n;
    t.d = info;
  }
  ++d.frames;
}
} // namespace
} // namespace kd

void swdk::gpu_timing_frame_start() {
  auto &t = kd::timing;
  if (!kd::timing_enabled())
    return;
  if (!t.reports) {
    t.reports = block_create(kd::kTimingSlots * kd::kTimingMarks * 16, "GPU pass timing");
    if (!t.reports)
      return;
    std::memset(t.reports.cpu, 0, t.reports.size);
    dklog("GPU timing on (perf.cfg gpu_timing): per-pass GPU time in the 30 s statistics");
  }
  // The frame that just finished: its fence signals once everything recorded before it has run.
  if (t.active) {
    kd::TimingSlot &previous = t.slots[t.current];
    dkCmdBufSignalFence(R.cmd, &previous.fence, true);
    previous.pending = true;
  }
  t.current = uint32_t(R.frame % kd::kTimingSlots);
  kd::timing_read(t.current);
  t.slots[t.current].marks = 0;
  t.slots[t.current].frame = R.frame + 1;
  t.active = true;
  // gpu_timing 2: the per-draw frame (see kd::DrawTiming)
  auto &d = kd::drawTiming;
  if (d.active) {
    dkCmdBufSignalFence(R.cmd, &d.fence, true);
    d.active = false;
    d.pending = true;
  } else if (d.pending && dkFenceWait(&d.fence, 0) == DkResult_Success) {
    kd::draw_timing_read();
    d.pending = false;
  }
  t.slots[t.current].drawTimed = false;
  if (kd::draw_timing_enabled() && !d.pending && R.frame % kd::kDrawPeriod == 0) {
    if (!d.reports) {
      d.reports = block_create(kd::kDrawMarks * 16, "GPU draw timing");
      if (d.reports)
        std::memset(d.reports.cpu, 0, d.reports.size);
    }
    if (d.reports) {
      d.info.clear();
      d.active = true;
      t.slots[t.current].drawTimed = true;
    }
  }
  kd::timing_mark(nullptr, kd::kMarkFrame);
}

bool swdk::gpu_timing_begin() {
  if (!kd::timing.active)
    return false;
  kd::timing_mark(nullptr);
  return true;
}
void swdk::gpu_timing_end(const char *label) {
  const std::string name(label);
  kd::timing_mark(&name);
}

void swdk::gpu_timing_report(double presents) {
  auto &t = kd::timing;
  if (!kd::timing_enabled() || t.frames == 0)
    return;
  std::vector<size_t> order(t.totals.size());
  for (size_t i = 0; i < order.size(); ++i)
    order[i] = i;
  std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return t.totals[a].ns > t.totals[b].ns; });
  const double f = double(t.frames);
  std::string top;
  for (size_t i = 0; i < order.size() && i < 10; ++i) {
    const auto &p = t.totals[order[i]];
    if (p.count == 0)
      break;
    char item[160];
    std::snprintf(item, sizeof item, "%s%s %.2f ms (%.1fx, max %.2f)", top.empty() ? "" : "; ",
                  t.names[order[i]].c_str(), double(p.ns) / f / 1e6, double(p.count) / f, double(p.maxNs) / 1e6);
    top += item;
  }
  const double gaps = double(t.gapFrames ? t.gapFrames : 1);
  dklog("GPU time per frame (%llu of %.0f frames read, %llu dropped, %llu mark overflows): frame span %.2f ms "
        "(max %.2f), idle before frame %.2f ms (max %.2f), render passes %.2f ms; %s",
        (unsigned long long)t.frames, presents, (unsigned long long)t.dropped, (unsigned long long)t.overflow,
        double(t.spanNs) / f / 1e6, double(t.maxSpanNs) / 1e6, double(t.gapNs) / gaps / 1e6,
        double(t.maxGapNs) / 1e6, double(t.passNs) / f / 1e6, top.c_str());
  for (auto &p : t.totals)
    p = {};
  t.frames = t.dropped = t.overflow = t.spanNs = t.passNs = t.maxSpanNs = 0;
  t.gapNs = t.gapFrames = t.maxGapNs = 0;
  auto &d = kd::drawTiming;
  if (d.frames == 0)
    return;
  std::vector<const kd::DrawTotal *> draws;
  for (auto &[key, total] : d.totals)
    draws.push_back(&total);
  std::sort(draws.begin(), draws.end(), [](auto *a, auto *b) { return a->ns > b->ns; });
  std::string list;
  for (size_t i = 0; i < draws.size() && i < 14; ++i) {
    const auto &x = *draws[i];
    char item[200];
    std::snprintf(item, sizeof item, "%s%s #%u fs=%08x %u verts%s%s%s %.2f ms", list.empty() ? "" : "; ",
                  x.d.pass < t.names.size() ? t.names[x.d.pass].c_str() : "?", x.d.index, uint32_t(x.d.fs),
                  x.d.count, x.d.instances > 1 ? " instanced" : "", x.d.blend ? " blend" : "",
                  x.d.depthWrite ? " zwrite" : "", double(x.ns) / double(x.n) / 1e6);
    list += item;
  }
  dklog("GPU draws (%llu sampled frames, barrier-inflated, ms per sampled frame): %s", (unsigned long long)d.frames,
        list.c_str());
  d.totals.clear();
  d.frames = 0;
}

namespace kd {
uint64_t offset(const BoundGroup &g, const Binding &b) {
  return b.offset + (b.dynamic >= 0 && size_t(b.dynamic) < g.offsets.size() ? g.offsets[b.dynamic] : 0);
}
// Binds what the pipeline's slots read from the groups that changed.
void bind_slots(const BindingPlan &plan) {
  const auto binding_of = [](uint32_t group, uint32_t binding) {
    auto *found = group < kGroups ? state.groups[group].group : nullptr;
    return found ? found->find(binding) : nullptr;
  };
  DkResHandle handles[32];
  uint32_t first = 0, count = 0;
  DkStage stage = DkStage_Vertex;
  const auto flush = [&] {
    if (count)
      dkCmdBufBindTextures(R.cmd, stage, first, handles, count);
    count = 0;
  };
  for (uint32_t dirty = state.dirtyGroups; dirty; dirty &= dirty - 1) {
    const uint32_t index = uint32_t(std::countr_zero(dirty));
    auto &g = state.groups[index];
    for (const PlanSlot &s : plan[index]) {
      const DkStage slotStage = s.stage ? DkStage_Fragment : DkStage_Vertex;
      if (s.kind == SlotBinding::Kind::Sampler) {
        auto *b = binding_of(s.group, s.binding);
        auto *sampler = binding_of(s.samplerGroup, s.samplerBinding);  // none: textureLoad
        const DkResHandle h = texture_handle(b ? find_view(b->view.Get()) : nullptr,
                                             sampler ? find_sampler(sampler->sampler.Get()) : nullptr);
        if (!state.bindings.texture(s.stage, s.slot, h))
          continue;
        if (count && (slotStage != stage || s.slot != first + count || count == std::size(handles)))
          flush();
        if (!count) {
          first = s.slot;
          stage = slotStage;
        }
        handles[count++] = h;
        continue;
      }
      auto *b = g.group ? g.group->find(s.binding) : nullptr;
      if (!b || !b->buffer)
        fatal("Missing buffer binding %u:%u", index, s.binding);
      const uint64_t off = offset(g, *b);
      if (off > b->buffer->size)
        fatal("Buffer binding offset out of bounds");
      const uint64_t n = std::min(b->size, b->buffer->size - off);
      const DkGpuAddr address = b->buffer->mem.gpu + off;
      if (s.kind == SlotBinding::Kind::Uniform) {
        if (state.bindings.uniform(s.stage, s.slot, address, n))
          dkCmdBufBindUniformBuffer(R.cmd, slotStage, s.slot, address, n);
      } else if (state.bindings.storage(s.stage, s.slot, address, n)) {
        dkCmdBufBindStorageBuffer(R.cmd, slotStage, s.slot, address, n);
      }
    }
  }
  flush();
  state.dirtyGroups = 0;
}
const BindingPlan *binding_plan(const Pipeline &p) {
  static std::set<BindingPlan> known;
  BindingPlan plan;
  for (uint8_t stage = 0; stage < 2; ++stage)
    for (const SlotBinding &s : (stage ? p.fs : p.vs).slots) {
      if (s.kind == SlotBinding::Kind::Immediates)
        continue;
      const bool image = s.kind == SlotBinding::Kind::Sampler;
      const uint32_t samplerGroup = image ? std::min(s.samplerGroup, kGroups) : 0;  // kGroups: read without a sampler
      if (s.group >= kGroups || s.slot >= 32)
        fatal("Invalid bind group");
      const PlanSlot slot{stage, s.kind, uint8_t(s.slot), uint8_t(s.group), uint8_t(samplerGroup),
                          s.binding, image ? s.samplerBinding : 0};
      plan[s.group].push_back(slot);
      if (image && samplerGroup != s.group && samplerGroup < kGroups)
        plan[samplerGroup].push_back(slot);  // a new sampler group changes the slot too
    }
  for (auto &slots : plan)
    std::sort(slots.begin(), slots.end());
  return &*known.insert(std::move(plan)).first;
}
// The command words `emit` writes, without sending them.
template <class F> Words command_words(F &&emit) {
  static const DkCmdBuf recorder = [] {
    DkCmdBufMaker m;
    dkCmdBufMakerDefaults(&m, R.device);
    return dkCmdBufCreate(&m);
  }();
  uint32_t words[512];
  dkCmdBufBeginCaptureCmds(recorder, words, std::size(words));
  emit(recorder);
  return {words, words + dkCmdBufEndCaptureCmds(recorder)};
}
// A pipeline's first draw: its state as command words.
void prepare(Pipeline &p) {
  if (!shader_usable(p.vs.shader) || !shader_usable(p.fs.shader))
    fatal("Native shader could not be loaded");
  static std::set<Words> known;
  const auto intern = [](Words words) { return &*known.insert(std::move(words)).first; };
  p.words[0] = intern(command_words([&](DkCmdBuf c) {
    const DkShader *shaders[] = {&p.vs.shader->shader, &p.fs.shader->shader};
    dkCmdBufBindShaders(c, DkStageFlag_Vertex | DkStageFlag_Fragment, shaders, 2);
  }));
  p.words[1] = intern(command_words([&](DkCmdBuf c) {
    dkCmdBufBindRasterizerState(c, &p.raster);
    dkCmdBufSetDepthBias(c, p.bias[0], p.bias[1], p.bias[2]);
  }));
  p.words[2] = intern(command_words([&](DkCmdBuf c) { dkCmdBufBindDepthStencilState(c, &p.depth); }));
  // deko3d 0.5.0 sends the colour's destination factor for the alpha one too (the last word of the blend
  // state) and never turns the separate alpha equation on (IndependentBlend[0].SeparateAlpha, method 0x780).
  Words color = command_words([&](DkCmdBuf c) {
    dkCmdBufBindColorState(c, &p.color);
    dkCmdBufBindColorWriteState(c, &p.write);
    dkCmdBufBindBlendStates(c, 0, &p.blend, 1);
  });
  auto alpha = p.blend;
  alpha.dstColorBlendFactor = alpha.dstAlphaBlendFactor;
  color.back() = command_words([&](DkCmdBuf c) { dkCmdBufBindBlendStates(c, 0, &alpha, 1); }).back();
  color.push_back(0x80010780u);
  p.words[3] = intern(std::move(color));
  p.words[4] = intern(command_words([&](DkCmdBuf c) {
    dkCmdBufBindVtxAttribState(c, p.attributes.empty() ? nullptr : p.attributes.data(), p.attributes.size());
    dkCmdBufBindVtxBufferState(c, p.vertexStates.empty() ? nullptr : p.vertexStates.data(), p.vertexStates.size());
  }));
  p.plan = binding_plan(p);
}
void bind_pipeline() {
  Pipeline *p = state.pipeline;
  if (!p)
    fatal("Draw without pipeline");
  if (state.boundPipeline != p) {
    if (!p->plan)
      prepare(*p);
    for (size_t i = 0; i < p->words.size(); ++i)
      if (state.words[i] != p->words[i]) {
        state.words[i] = p->words[i];
        dkCmdBufReplayCmds(R.cmd, state.words[i]->data(), uint32_t(state.words[i]->size()));
      }
    // Bindings live in slots of their own, which no pipeline state touches: they stay until the plan changes.
    if (state.plan != p->plan) {
      state.plan = p->plan;
      state.dirtyGroups = (1u << kGroups) - 1;
    }
    state.boundPipeline = p;
  }
  for (auto *shader : {p->vs.shader, p->fs.shader})  // only this thread writes the count
    shader->usedDraws.store(shader->usedDraws.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  code_make_visible();
  if (state.dirtyGroups != 0)
    bind_slots(*p->plan);
}
#ifdef COS_DK_DEBUG_LIB
#include "gx_probe.inc"
#endif
void draw(bool indexed, uint32_t count, uint32_t instances, uint32_t first, int32_t base,
          uint32_t firstInstance) {
  GpuCheckpoint checkpoint(indexed ? "indexed draw" : "draw", count, instances, first);
  bind_pipeline();
#ifdef COS_DK_DEBUG_LIB
  // Probe before the real draw: the depth comparison must see the same depth
  // image the real draw will see, rather than its own already-written depth.
  probe_draw(indexed, count, instances, first, base, firstInstance);
  bind_pipeline();
#endif
  ++state.draws;
  ++g_work.draws;
  const auto *p = state.pipeline;
  const bool timed = drawTiming.active && drawTiming.info.size() < kDrawMarks / 2;
  if (timed)
    draw_mark(uint32_t(drawTiming.info.size() * 2));
  if (indexed) {
    if (!state.index)
      fatal("Missing index buffer");
    if (state.bindings.index(state.index->mem.gpu + state.indexOffset, state.indexFormat))
      dkCmdBufBindIdxBuffer(R.cmd, state.indexFormat, state.index->mem.gpu + state.indexOffset);
    dkCmdBufDrawIndexed(R.cmd, p->topology, count, instances, first, base, firstInstance);
  } else {
    dkCmdBufDraw(R.cmd, p->topology, count, instances, first, firstInstance);
  }
  if (timed) {
    draw_mark(uint32_t(drawTiming.info.size() * 2 + 1));
    drawTiming.info.push_back({pass_id(state.passLabel), uint16_t(std::min<uint64_t>(state.draws - 1, 0xFFFF)), count,
                               instances, p->fs.shader ? p->fs.shader->glslHash : 0,
                               (p->color.blendEnableMask & 1) != 0, bool(p->depth.depthWriteEnable)});
  }
#ifdef COS_DK_DEBUG_LIB
  probe_after_draw();
#endif
  checkpoint.finish();
}

bool trace_frame() {
  static const int period = kartpad_opt ? kartpad_opt("gpu_frame_trace", 0) : 0;
  return period > 0 && (R.frame + 1) % uint64_t(period) == 0;
}

// ---- copies out of hardware-compressed render targets (dk_objects.cpp make_texture, perf.cfg gpu_compression)
// The copy engine reads compressed colour slowly (SFA-NX, same adapter: a ~2 ms gap per frame in its GPU
// timings) and compressed depth wrongly, so these copies are draws: the texture unit decompresses as it
// samples. Called between render passes; the next pass begin rebinds targets and resets the draw state.
bool draw_copy(const DkImageView &sv, const DkImageView &dv, uint32_t w, uint32_t h, const DkScissor &sc,
               int32_t dx, int32_t dy) {
  static DkShader vs{}, fs{};
  static int loaded = 0;
  if (loaded == 0) {
    loaded = code_load(vs, text_vsh_dksh, text_vsh_dksh_size, "copy vertex") &&
                     code_load(fs, copy_fsh_dksh, copy_fsh_dksh_size, "copy fragment")
                 ? 1
                 : -1;
    dklog("image copies from compressed targets: by draw %s", loaded > 0 ? "on" : "OFF (shaders failed)");
  }
  if (loaded < 0)
    return false;
  StreamAlloc u = stream_alloc(16, DK_UNIFORM_BUF_ALIGNMENT);
  const uint32_t slot = u ? image_slot_alloc() : 0;
  if (slot == 0)
    return false;
  const int32_t offset[4] = {dx, dy, 0, 0};
  std::memcpy(u.cpu, offset, sizeof offset);
  const DkImageView *targets[] = {&dv};
  dkCmdBufBindRenderTargets(R.cmd, targets, 1, nullptr);
  bind_2d_state(false);
  const DkViewport vp = {0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
  dkCmdBufSetViewports(R.cmd, 0, &vp, 1);
  dkCmdBufSetScissors(R.cmd, 0, &sc, 1);
  write_image_view_descriptor(slot, sv);
  const DkResHandle handle = dkMakeTextureHandle(slot, kSamplerNearestClamp);
  const DkShader *sh[] = {&vs, &fs};
  code_make_visible();
  dkCmdBufBindVtxAttribState(R.cmd, nullptr, 0);
  dkCmdBufBindVtxBufferState(R.cmd, nullptr, 0);
  dkCmdBufBindShaders(R.cmd, DkStageFlag_Vertex | DkStageFlag_Fragment, sh, 2);
  dkCmdBufBindTextures(R.cmd, DkStage_Fragment, 0, &handle, 1);
  dkCmdBufBindUniformBuffer(R.cmd, DkStage_Fragment, 0, u.gpu, 16);
  ++g_work.draws;  // work: the barrier after it must not be deduplicated away
  dkCmdBufDraw(R.cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
  image_slot_free(slot);
  return true;
}

namespace {
// Formats a float fragment output writes back bit-exactly from a texelFetch of the same format.
bool float_exact(DkImageFormat f) {
  switch (f) {
  case DkImageFormat_RGBA8_Unorm:
  case DkImageFormat_BGRA8_Unorm:
  case DkImageFormat_RGB10A2_Unorm:
  case DkImageFormat_RGB565_Unorm:
  case DkImageFormat_RG8_Unorm:
  case DkImageFormat_R8_Unorm:
  case DkImageFormat_RGBA16_Float:
  case DkImageFormat_RGBA32_Float:
  case DkImageFormat_R32_Float:
    return true;
  default:
    return false;
  }
}
void log_compressed_fallback(const char *what, const Tex *st, const Tex *dt) {
  static int logged = 0;
  if (logged++ < 8)
    dklog("WARNING: %s %s (%ux%u fmt %d) -> %s by the copy engine (compressed data, may be wrong)", what,
          st ? st->label.c_str() : "?", st ? st->width : 0, st ? st->height : 0, st ? int(st->format) : 0,
          dt ? dt->label.c_str() : "buffer");
}
// Scratch images for readable_copy, one per format, grown as needed. Commands run in order with full
// barriers in between, so one image per format serves every copy of a frame.
struct Scratch {
  DkImage image{};
  ImageAlloc mem;
  uint32_t width = 0, height = 0;
};
std::unordered_map<int, Scratch> scratches;
} // namespace

bool readable_copy(Tex *st, const DkImageView &sv, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   DkImageView &out) {
  if (!st || !st->hwCompression)
    return false;
  // Depth comes out as its float value (the depth snapshot reads R32 floats).
  const DkImageFormat format = st->depth ? DkImageFormat_R32_Float : st->format;
  if (st->samples != 1 || !float_exact(format)) {
    log_compressed_fallback("readback", st, nullptr);
    return false;
  }
  Scratch &s = scratches[int(format)];
  if (s.width < w || s.height < h) {
    const uint32_t sw = std::max(w, s.width), sh = std::max(h, s.height);
    if (s.mem.block)
      image_free_later(s.mem);
    s = {};
    DkImageLayoutMaker m;
    dkImageLayoutMakerDefaults(&m, R.device);
    m.type = DkImageType_2D;
    m.format = format;
    m.dimensions[0] = sw;
    m.dimensions[1] = sh;
    m.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
    image_tile_size_fix(m, sh);
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &m);
    s.mem = image_alloc(uint32_t(dkImageLayoutGetSize(&layout)), dkImageLayoutGetAlignment(&layout));
    if (!s.mem.block)
      return false;
    dkImageInitialize(&s.image, &layout, s.mem.block, s.mem.offset);
    s.width = sw;
    s.height = sh;
    dklog("readback scratch: %ux%u format %d for copies out of compressed targets", sw, sh, int(format));
  }
  DkImageView target;
  dkImageViewDefaults(&target, &s.image);
  if (!draw_copy(sv, target, s.width, s.height, DkScissor{0, 0, w, h}, int32_t(x), int32_t(y)))
    return false;
  barrier();
  dkImageViewDefaults(&out, &s.image);
  return true;
}

// Image -> image out of a compressed source, as a draw. Needs a drawable destination of the same format.
bool copy_by_draw(Tex *st, Tex *dt, const WGPUTexelCopyTextureInfo &s, const WGPUTexelCopyTextureInfo &d,
                  const WGPUExtent3D &n, const DkImageView &sv, const DkImageView &dv) {
  if (!st || !st->hwCompression)
    return false;
  if (!dt || !dt->valid || !dt->drawable || st->depth || dt->depth || st->format != dt->format ||
      !float_exact(st->format) || st->samples != 1 || dt->samples != 1 || st->layers != 1 || dt->layers != 1 ||
      n.depthOrArrayLayers != 1 || s.origin.z != 0 || d.origin.z != 0) {
    log_compressed_fallback("image copy", st, dt);
    return false;
  }
  const uint32_t w = std::max(1u, dt->width >> d.mipLevel), h = std::max(1u, dt->height >> d.mipLevel);
  if (d.origin.x + n.width > w || d.origin.y + n.height > h)
    return false;
  return draw_copy(sv, dv, w, h, DkScissor{d.origin.x, d.origin.y, n.width, n.height},
                   int32_t(s.origin.x) - int32_t(d.origin.x), int32_t(s.origin.y) - int32_t(d.origin.y));
}
} // namespace kd

extern "C" void kartpad_deko_log_failure_context() {
  // A driver failure may arrive while the fence mutex is held. Avoid waiting
  // for the object mutex in the reverse order on this diagnostic path.
  std::unique_lock lock(kd::mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    std::fprintf(stderr, "[gpu-submit] replay context busy\n");
    return;
  }
  const auto stats = swdk::submit_stats();
#if defined(COS_DK_GPU_CHECKPOINTS) || defined(COS_DK_GPU_FLUSHES)
  kd::log_gpu_operation_context();
#endif
  const auto *pipeline = kd::state.pipeline;
  const auto *view = kd::state.target;
  const auto *texture = view ? view->tex : nullptr;
  std::fprintf(stderr,
      "[gpu-submit] frame=%llu submits=%llu pass_draws=%llu pipeline=%s "
      "vs=%016llx fs=%016llx target=%s (%ux%u) buffers=%zu\n",
      static_cast<unsigned long long>(swdk::R.frame + 1),
      static_cast<unsigned long long>(stats.submits),
      static_cast<unsigned long long>(kd::state.draws), pipeline ? pipeline->label.c_str() : "<none>",
      static_cast<unsigned long long>(pipeline && pipeline->vs.shader ? pipeline->vs.shader->glslHash : 0),
      static_cast<unsigned long long>(pipeline && pipeline->fs.shader ? pipeline->fs.shader->glslHash : 0),
      texture ? texture->label.c_str() : "<none>", texture ? texture->width : 0,
      texture ? texture->height : 0, kd::buffers.size());
}

void kd::BeginPass::operator()() {
  if (skip)
    return;
  GpuCheckpoint checkpoint("begin render pass");
  open();
  barrier(R.zcull ? DkInvalidateFlags_Zcull : 0u, true);  // perf.cfg gpu_zcull: device.cpp
  timing_mark(nullptr);
  state.reset();
  if (draw_timing_enabled())
    state.passLabel = label;
  auto *v = find_view(view.Get());
  auto *d = depth ? find_view(depth.Get()) : nullptr;
  if (!v || !v->tex->valid)
    fatal("Invalid native render target");
  const uint32_t width = v->tex->width >> v->baseMip, height = v->tex->height >> v->baseMip;
  if (trace_frame())
    dklog("trace: frame %llu pass %s -> %s %ux%u%s, depth %s, clear colour %d depth %d",
          (unsigned long long)R.frame + 1, label.c_str(), v->tex->label.c_str(), width, height,
          v->tex->hwCompression ? " (c)" : "", d ? d->tex->label.c_str() : "none", int(clear), int(clearDepth && d));
  const DkImageView *targets[] = {&v->view};
  const uint64_t pixels = uint64_t(width) * height;
  ++g_work.passes;
  g_work.passPixels += pixels;
  dkCmdBufBindRenderTargets(R.cmd, targets, 1, d ? &d->view : nullptr);
  set_view(0, 0, width, height);
  state.target = v;
  state.depthTarget = d;
  state.viewport = {0, 0, float(width), float(height), 0, 1};
  state.scissor = {0, 0, width, height};
  if (clear) {
    const float c[] = {float(color.r), float(color.g), float(color.b), float(color.a)};
    dkCmdBufClearColor(R.cmd, 0, DkColorMask_RGBA, c);
    ++g_work.clears;
    g_work.clearPixels += pixels;
  }
  if (clearDepth && d) {
    dkCmdBufClearDepthStencil(R.cmd, true, z, 0, 0);
    ++g_work.clears;
    g_work.clearPixels += pixels;
  }
  checkpoint.finish(true);
}

extern "C" {
WGPUCommandEncoder __wrap_wgpuDeviceCreateCommandEncoder(WGPUDevice, const WGPUCommandEncoderDescriptor *) {
  return reinterpret_cast<WGPUCommandEncoder>(new kd::Encoder);
}
void __wrap_wgpuCommandEncoderAddRef(WGPUCommandEncoder h) {
  kd::encoder(h)->refs.fetch_add(1, std::memory_order_relaxed);
}
void __wrap_wgpuCommandEncoderRelease(WGPUCommandEncoder h) { kd::drop(kd::encoder(h)); }
// The command buffer is the encoder: nothing may be recorded after Finish.
WGPUCommandBuffer __wrap_wgpuCommandEncoderFinish(WGPUCommandEncoder h, const WGPUCommandBufferDescriptor *) {
  __wrap_wgpuCommandEncoderAddRef(h);
  return reinterpret_cast<WGPUCommandBuffer>(h);
}
void __wrap_wgpuCommandBufferAddRef(WGPUCommandBuffer h) {
  __wrap_wgpuCommandEncoderAddRef(reinterpret_cast<WGPUCommandEncoder>(h));
}
void __wrap_wgpuCommandBufferRelease(WGPUCommandBuffer h) {
  __wrap_wgpuCommandEncoderRelease(reinterpret_cast<WGPUCommandEncoder>(h));
}
WGPURenderPassEncoder
__wrap_wgpuCommandEncoderBeginRenderPass(WGPUCommandEncoder e, const WGPURenderPassDescriptor *desc) {
  const auto &target = desc->colorAttachments[0];
  kd::BeginPass begin;
  begin.view = kd::keep(target.view);
  begin.label = kd::str(desc->label);
  begin.color = target.clearValue;
  begin.clear = target.loadOp == WGPULoadOp_Clear;
  if (const auto *depth = desc->depthStencilAttachment) {
    begin.depth = kd::keep(depth->view);
    begin.clearDepth = depth->depthLoadOp == WGPULoadOp_Clear;
    begin.z = depth->depthClearValue;
  }
  auto &recorded = kd::record(e, std::move(begin));
  return reinterpret_cast<WGPURenderPassEncoder>(new kd::Pass{
      .encoder = kd::Kept(kd::encoder(e)), .begin = &recorded, .work = recorded.clear || recorded.clearDepth});
}
void __wrap_wgpuRenderPassEncoderAddRef(WGPURenderPassEncoder p) {
  kd::pass(p)->refs.fetch_add(1, std::memory_order_relaxed);
}
void __wrap_wgpuRenderPassEncoderRelease(WGPURenderPassEncoder p) { kd::drop(kd::pass(p)); }
void __wrap_wgpuRenderPassEncoderPushDebugGroup(WGPURenderPassEncoder, WGPUStringView) {}
void __wrap_wgpuRenderPassEncoderPopDebugGroup(WGPURenderPassEncoder) {}
void __wrap_wgpuRenderPassEncoderInsertDebugMarker(WGPURenderPassEncoder, WGPUStringView) {}
void __wrap_wgpuRenderPassEncoderEnd(WGPURenderPassEncoder p) {
  static const bool skipEmpty = !kartpad_opt || kartpad_opt("gpu_skip_empty_passes", 1) != 0;
  auto *begin = kd::pass(p)->begin;
  begin->skip = skipEmpty && !kd::pass(p)->work;
  kd::record_pass(p, [begin] {
    if (begin->skip)
      return;
    const std::string &label = begin->label;
    kd::GpuCheckpoint checkpoint("end render pass");
    // The zcull flag here too, so the next pass begin's barrier (which carries it) is deduplicated.
    kd::barrier(swdk::R.zcull ? DkInvalidateFlags_Zcull : 0u, true);
    kd::timing_mark(&label);
    if (kd::trace_frame())
      swdk::dklog("trace:   %s end: %llu draws", label.c_str(), (unsigned long long)kd::state.draws);
    if (swdk::capture_frame()) {
      auto *v = kd::state.target;
      if (v && v->tex->valid) {
        swdk::dklog("pixel pass: %s target=%s draws=%llu", label.c_str(), v->tex->label.c_str(),
                    (unsigned long long)kd::state.draws);
        swdk::capture_image(v->view, std::max(1u, v->tex->width >> v->baseMip),
                            std::max(1u, v->tex->height >> v->baseMip), v->tex->format,
                            label.c_str());
      }
      if (const auto *pipeline = kd::state.pipeline) {
        for (const auto *stage : {&pipeline->vs, &pipeline->fs}) {
          for (const auto &slot : stage->slots) {
            if (slot.kind != swdk::SlotBinding::Kind::Sampler)
              continue;
            auto *images = kd::state.groups[slot.group].group;
            auto *b = images ? images->find(slot.binding) : nullptr;
            auto *source = b ? kd::find_view(b->view.Get()) : nullptr;
            swdk::dklog("pixel input: %s binding=%u:%u native_slot=%u texture=%s valid=%d",
                        label.c_str(), slot.group, slot.binding, slot.slot,
                        source ? source->tex->label.c_str() : "MISSING",
                        source && source->tex->valid);
            if (source && source->tex->valid) {
              auto sourceLabel = std::string("input ") + source->tex->label;
              swdk::capture_image(source->view, std::max(1u, source->tex->width >> source->baseMip),
                                  std::max(1u, source->tex->height >> source->baseMip),
                                  source->tex->format, sourceLabel.c_str());
            }
          }
        }
      }
    }
    checkpoint.finish(true);
  });
}
void __wrap_wgpuRenderPassEncoderSetPipeline(WGPURenderPassEncoder p, WGPURenderPipeline h) {
  kd::record_pass(p, [pipeline = kd::Kept(kd::pipeline(h))] { kd::state.pipeline = pipeline.object; });
}
static void set_group(uint32_t i, kd::Group *g, const std::array<uint32_t, 8> &offsets) {
  auto &bound = kd::state.groups[i];
  if (bound.group != g || bound.offsets != offsets) {
    bound = {g, offsets};
    kd::state.dirtyGroups |= 1u << i;
  }
}
void __wrap_wgpuRenderPassEncoderSetBindGroup(WGPURenderPassEncoder p, uint32_t i, WGPUBindGroup h,
                                              size_t n, const uint32_t *offsets) {
  std::array<uint32_t, 8> o{};
  if (n > o.size())
    swdk::fatal("Too many dynamic offsets");
  if (i >= kd::kGroups)
    swdk::fatal("Invalid bind group");
  std::copy_n(offsets, n, o.begin());
  auto *g = kd::group(h);
  auto &last = kd::pass(p)->lastGroups[i];
  if (!g || last == g) {
    kd::record_pass(p, [i, g, o] { set_group(i, g, o); });
  } else {
    last = g;
    kd::record_pass(p, [i, o, kept = kd::Kept(g)] { set_group(i, kept.object, o); });
  }
}
void __wrap_wgpuRenderPassEncoderSetViewport(WGPURenderPassEncoder p, float x, float y, float w,
                                             float h, float near, float far) {
  kd::record_pass(p, [=] {
    DkViewport v{x, y, w, h, near, far};
    kd::state.viewport = v;
    dkCmdBufSetViewports(swdk::R.cmd, 0, &v, 1);
  });
}
void __wrap_wgpuRenderPassEncoderSetScissorRect(WGPURenderPassEncoder p, uint32_t x, uint32_t y,
                                                uint32_t w, uint32_t h) {
  kd::record_pass(p, [=] {
    DkScissor s{x, y, w, h};
    kd::state.scissor = s;
    dkCmdBufSetScissors(swdk::R.cmd, 0, &s, 1);
  });
}
} // extern "C"

void kartpad_deko_pass_clear(WGPURenderPassEncoder p, const float color[4], bool clearColor, bool clearAlpha,
                             bool clearDepth, float depth, unsigned x, unsigned y, unsigned width, unsigned height) {
  const std::array<float, 4> c{color[0], color[1], color[2], color[3]};
  kd::record_pass_work(p, [=] {
    const uint32_t mask = (clearColor ? uint32_t(DkColorMask_RGB) : 0u) | (clearAlpha ? uint32_t(DkColorMask_A) : 0u);
    const bool depthToo = clearDepth && kd::state.depthTarget;
    if ((!mask && !depthToo) || width == 0 || height == 0)
      return;
    const DkScissor s{x, y, width, height};
    dkCmdBufSetScissors(swdk::R.cmd, 0, &s, 1);
    if (mask) {
      dkCmdBufClearColor(swdk::R.cmd, 0, mask, c.data());
      ++swdk::g_work.clears;
      swdk::g_work.clearPixels += uint64_t(width) * height;
    }
    if (depthToo) {
      dkCmdBufClearDepthStencil(swdk::R.cmd, true, depth, 0, 0);
      ++swdk::g_work.clears;
      swdk::g_work.clearPixels += uint64_t(width) * height;
    }
    dkCmdBufSetScissors(swdk::R.cmd, 0, &kd::state.scissor, 1);  // the pass's own scissor again
  });
}

void kartpad_deko_draw_gx(WGPURenderPassEncoder p, WGPURenderPipeline pipeline, WGPUBindGroup uniforms,
                          unsigned uniformOffset, WGPUBindGroup textures, unsigned indexCount, unsigned instances,
                          unsigned firstIndex) {
  auto *pass = kd::pass(p);
  for (const auto [index, handle] : {std::pair{1u, uniforms}, std::pair{2u, textures}})
    if (auto *g = kd::group(handle); g && pass->lastGroups[index] != g) {
      pass->lastGroups[index] = g;
      kd::record_pass(p, [kept = kd::Kept(g)] {});  // only the reference
    }
  kd::record_pass_work(p, [pipeline = kd::pipeline(pipeline), uniforms = kd::group(uniforms), textures = kd::group(textures),
                           uniformOffset, indexCount, instances, firstIndex] {
    kd::state.pipeline = pipeline;
    auto &uniform = kd::state.groups[1];
    if (uniform.group != uniforms || uniform.offsets[0] != uniformOffset) {
      uniform.group = uniforms;
      uniform.offsets[0] = uniformOffset;
      kd::state.dirtyGroups |= 1u << 1;
    }
    if (textures && kd::state.groups[2].group != textures) {
      kd::state.groups[2].group = textures;
      kd::state.dirtyGroups |= 1u << 2;
    }
    kd::draw(true, indexCount, instances, firstIndex, 0, 0);
  });
}

extern "C" {
void __wrap_wgpuRenderPassEncoderSetBlendConstant(WGPURenderPassEncoder p, const WGPUColor *color) {
  auto c = *color;
  kd::record_pass(p, [=] { dkCmdBufSetBlendConst(swdk::R.cmd, c.r, c.g, c.b, c.a); });
}
void __wrap_wgpuRenderPassEncoderSetIndexBuffer(WGPURenderPassEncoder p, WGPUBuffer h,
                                                WGPUIndexFormat fmt, uint64_t off, uint64_t size) {
  kd::Lock l(kd::mutex);
  auto b = kd::required(kd::buffers, h, __func__);
  kd::record_pass(p, [=] {
    kd::state.index = b.get();
    kd::state.indexOffset = off;
    kd::state.indexFormat = fmt == WGPUIndexFormat_Uint32 ? DkIdxFormat_Uint32 : DkIdxFormat_Uint16;
  });
}
void __wrap_wgpuRenderPassEncoderSetVertexBuffer(WGPURenderPassEncoder p, uint32_t slot,
                                                 WGPUBuffer h, uint64_t off, uint64_t size) {
  kd::Lock l(kd::mutex);
  auto b = kd::required(kd::buffers, h, __func__);
  if (off > b->size)
    swdk::fatal("Vertex buffer offset out of bounds");
  if (size == WGPU_WHOLE_SIZE)
    size = b->size - off;
  if (size > UINT32_MAX || size > b->size - off)
    swdk::fatal("Invalid vertex buffer size");
  kd::record_pass(p, [=] {
    DkBufExtents e{b->mem.gpu + off, uint32_t(size)};
    dkCmdBufBindVtxBuffers(swdk::R.cmd, slot, &e, 1);
  });
}
void __wrap_wgpuRenderPassEncoderDraw(WGPURenderPassEncoder p, uint32_t count, uint32_t instances,
                                      uint32_t first, uint32_t firstInstance) {
  kd::record_pass_work(p, [=] { kd::draw(false, count, instances, first, 0, firstInstance); });
}
void __wrap_wgpuRenderPassEncoderDrawIndexed(WGPURenderPassEncoder p, uint32_t count,
                                             uint32_t instances, uint32_t first, int32_t base,
                                             uint32_t firstInstance) {
  kd::record_pass_work(p, [=] { kd::draw(true, count, instances, first, base, firstInstance); });
}
void __wrap_wgpuQueueSubmit(WGPUQueue q, size_t n, const WGPUCommandBuffer *b) {
  swdk::frame_prewait();  // the GPU wait for the next frame's slot, outside the lock (dk.h)
  kd::Lock l(kd::mutex);
  kd::open();
  for (size_t i = 0; i < n; ++i)
    reinterpret_cast<kd::Encoder *>(b[i])->commands.run();
  kd::state.reset();  // its plain pointers end with the command lists
  // Kick the GPU off now: dkQueueSubmitCommands only queues, so without a flush the frame's passes
  // waited for the presenter's dkQueuePresentImage at boundary + 6.5 ms (hw-gpu11: menus at
  // GPU span + ~8 ms per frame, 46-52 fps with 11-13 ms of GPU work). perf.cfg gpu_submit_kickoff 0: old.
  static const bool kickoff = !kartpad_opt || kartpad_opt("gpu_submit_kickoff", 1) != 0;
  if (kickoff)
    swdk::submit_readback("Aurora queue submit");
  else
    swdk::submit("Aurora queue submit");
#ifdef COS_DK_GPU_FLUSHES
  kd::gpu_operation_queue_submitted();
#endif
  kd::retire_uploads();
  __real_wgpuQueueSubmit(q, 0, nullptr);  // Dawn's own work: map callbacks and buffer serials
}

void __wrap_wgpuCommandEncoderCopyBufferToBuffer(WGPUCommandEncoder e, WGPUBuffer src, uint64_t so,
                                                 WGPUBuffer dst, uint64_t off, uint64_t n) {
  kd::Lock l(kd::mutex);
  auto s = kd::required(kd::buffers, src, __func__), d = kd::required(kd::buffers, dst, __func__);
  // Pin the mapped generation, not a CPU copy. prepare_map() cannot hand this
  // memory to the producer again before this command and its GPU fence finish.
  auto source = s->active;
  kd::record(e, [=] {
    kd::GpuCheckpoint checkpoint("buffer copy", so, off, n);
    kd::open();
    kd::barrier();
    ++swdk::g_work.bufToBuf;
    dkCmdBufCopyBuffer(swdk::R.cmd, source->mem.gpu + so, d->mem.gpu + off, n);
    // DMA writes can replace uniforms/storage at an address the shader has
    // already cached. L2 invalidation alone does not invalidate that cache.
    kd::barrier(DkInvalidateFlags_Shader);
    source->used();
    checkpoint.finish(true);
  });
}
void __wrap_wgpuCommandEncoderCopyTextureToTexture(WGPUCommandEncoder e,
                                                   const WGPUTexelCopyTextureInfo *src,
                                                   const WGPUTexelCopyTextureInfo *dst,
                                                   const WGPUExtent3D *size) {
  auto sh = kd::keep(src->texture), dh = kd::keep(dst->texture);
  auto s = *src, d = *dst;
  auto n = *size;
  kd::record(e, [=] {
    kd::GpuCheckpoint checkpoint("image copy", n.width, n.height, n.depthOrArrayLayers);
    kd::open();
    kd::barrier();
    auto *st = kd::find_texture(sh.Get());
    auto *dt = kd::find_texture(dh.Get());
#if defined(COS_DK_GPU_CHECKPOINTS) || defined(COS_DK_GPU_FLUSHES)
    kd::gpu_operation_image_copy(*st, *dt, s, d);
#endif
    auto sv = kd::level_view(st, s.mipLevel), dv = kd::level_view(dt, d.mipLevel);
    if (kd::trace_frame())
      swdk::dklog("trace: copy %s (%u,%u) -> %s %ux%u (%u,%u) size %ux%u%s", st->label.c_str(), s.origin.x,
                  s.origin.y, dt->label.c_str(), dt->width, dt->height, d.origin.x, d.origin.y, n.width, n.height,
                  st->hwCompression ? " by draw" : "");
    if (kd::copy_by_draw(st, dt, s, d, n, sv, dv)) {
      ++swdk::g_work.texToTex;
      swdk::g_work.texToTexPixels += uint64_t(n.width) * n.height;
      kd::barrier();
      checkpoint.finish(true);
      return;
    }
    if (dt && dt->hwCompression)
      kd::log_compressed_fallback("image copy into", st, dt);
    auto sx = s.origin.x, sy = s.origin.y, dx = d.origin.x, dy = d.origin.y, w = n.width,
         h = n.height;
    if (st->compressed) {
      w = (w + st->blockW - 1) / st->blockW;
      h = (h + st->blockH - 1) / st->blockH;
      sx /= st->blockW;
      sy /= st->blockH;
      dx /= dt->blockW;
      dy /= dt->blockH;
    }
    DkImageRect sr{sx, sy, s.origin.z, w, h, n.depthOrArrayLayers},
        dr{dx, dy, d.origin.z, w, h, n.depthOrArrayLayers};
    ++swdk::g_work.texToTex;
    swdk::g_work.texToTexPixels += uint64_t(w) * h * n.depthOrArrayLayers;
    dkCmdBufCopyImage(swdk::R.cmd, &sv, &sr, &dv, &dr, 0);
    kd::barrier();
    checkpoint.finish(true);
  });
}
void __wrap_wgpuCommandEncoderCopyBufferToTexture(WGPUCommandEncoder e,
                                                  const WGPUTexelCopyBufferInfo *src,
                                                  const WGPUTexelCopyTextureInfo *dst,
                                                  const WGPUExtent3D *size) {
  kd::Lock l(kd::mutex);
  auto s = kd::required(kd::buffers, src->buffer, __func__)->active;
  auto t = kd::keep(dst->texture);
  auto layout = src->layout;
  auto d = *dst;
  auto n = *size;
  kd::record(e, [=] {
    kd::open();
    kd::barrier();
    auto *dt = kd::find_texture(t.Get());
    kd::GpuCheckpoint checkpoint("buffer to image", n.width, n.height, n.depthOrArrayLayers);
    auto dv = kd::level_view(dt, d.mipLevel);
    uint32_t row = layout.bytesPerRow == WGPU_COPY_STRIDE_UNDEFINED
                       ? ((n.width + dt->blockW - 1) / dt->blockW) * dt->blockBytes
                       : layout.bytesPerRow;
    uint32_t rows = layout.rowsPerImage == WGPU_COPY_STRIDE_UNDEFINED
                        ? (n.height + dt->blockH - 1) / dt->blockH
                        : layout.rowsPerImage;
    DkCopyBuf b{s->mem.gpu + layout.offset, row, row * rows};
    DkImageRect r{d.origin.x, d.origin.y, d.origin.z, n.width, n.height, n.depthOrArrayLayers};
    ++swdk::g_work.bufToTex;
    swdk::g_work.bufToTexBytes += uint64_t(row) * rows * n.depthOrArrayLayers;
    dkCmdBufCopyBufferToImage(swdk::R.cmd, &b, &dv, &r, 0);
    kd::barrier();
    s->used();
    checkpoint.finish(true);
  });
}
void __wrap_wgpuCommandEncoderCopyTextureToBuffer(WGPUCommandEncoder e,
                                                  const WGPUTexelCopyTextureInfo *src,
                                                  const WGPUTexelCopyBufferInfo *dst,
                                                  const WGPUExtent3D *size) {
  kd::Lock l(kd::mutex);
  auto d = kd::required(kd::buffers, dst->buffer, __func__);
  auto t = kd::keep(src->texture);
  auto layout = dst->layout;
  auto s = *src;
  auto n = *size;
  kd::record(e, [=] {
    kd::open();
    kd::barrier();
    auto *st = kd::find_texture(t.Get());
    kd::GpuCheckpoint checkpoint("image to buffer", n.width, n.height, n.depthOrArrayLayers);
    auto sv = kd::level_view(st, s.mipLevel);
    uint32_t row = layout.bytesPerRow == WGPU_COPY_STRIDE_UNDEFINED ? n.width * st->blockBytes
                                                                    : layout.bytesPerRow;
    uint32_t rows =
        layout.rowsPerImage == WGPU_COPY_STRIDE_UNDEFINED ? n.height : layout.rowsPerImage;
    DkCopyBuf b{d->mem.gpu + layout.offset, row, row * rows};
    DkImageRect r{s.origin.x, s.origin.y, s.origin.z, n.width, n.height, n.depthOrArrayLayers};
    DkImageView readable;
    if (st->hwCompression && n.depthOrArrayLayers == 1 && s.origin.z == 0 &&
        kd::readable_copy(st, sv, s.origin.x, s.origin.y, n.width, n.height, readable)) {
      sv = readable;
      r.x = r.y = 0;
    }
    ++swdk::g_work.texToBuf;
    dkCmdBufCopyImageToBuffer(swdk::R.cmd, &sv, &r, &b, 0);
    kd::barrier(DkInvalidateFlags_Shader);
    checkpoint.finish(true);
  });
}
void __wrap_wgpuCommandEncoderClearBuffer(WGPUCommandEncoder e, WGPUBuffer b, uint64_t off,
                                          uint64_t n) {
  kd::Lock l(kd::mutex);
  auto d = kd::required(kd::buffers, b, __func__);
  if (n == WGPU_WHOLE_SIZE)
    n = d->size - off;
  kd::record(e, [=] {
    kd::GpuCheckpoint checkpoint("buffer clear", off, n);
    kd::open();
    kd::barrier();
    std::vector<uint8_t> zero(n);
    auto temp = swdk::block_create(n, "buffer clear");
    memcpy(temp.cpu, zero.data(), n);
    ++swdk::g_work.bufToBuf;
    dkCmdBufCopyBuffer(swdk::R.cmd, temp.gpu, d->mem.gpu + off, n);
    swdk::block_free_deferred(temp.block);
    kd::barrier(DkInvalidateFlags_Shader);
    checkpoint.finish(true);
  });
}

// Queue writes execute before subsequent command buffers, under the same lock.
void __wrap_wgpuQueueWriteBuffer(WGPUQueue q, WGPUBuffer h, uint64_t off, const void *data,
                                 size_t n) {
  swdk::frame_prewait();
  kd::Lock l(kd::mutex);
  auto b = kd::required(kd::buffers, h, __func__);
  kd::GpuCheckpoint checkpoint("buffer upload", off, n);
  kd::open();
  kd::barrier();
  auto temp = kd::upload_allocation(n);
  memcpy(temp->mem.cpu, data, n);
  ++swdk::g_work.bufUploads;
  swdk::g_work.bufUploadBytes += n;
  dkCmdBufCopyBuffer(swdk::R.cmd, temp->mem.gpu, b->mem.gpu + off, n);
  temp->used();
  kd::barrier(DkInvalidateFlags_Shader);
  checkpoint.finish(true);
}
void __wrap_wgpuQueueWriteTexture(WGPUQueue q, const WGPUTexelCopyTextureInfo *dst,
                                  const void *data, size_t bytes,
                                  const WGPUTexelCopyBufferLayout *layout,
                                  const WGPUExtent3D *size) {
  // perf.cfg gpu_upload_defer (default 1): with no frame open, an upload copies its pixels to staging
  // now and records the GPU copy when the next frame opens (kd::flush_deferred_uploads, from kd::open),
  // instead of opening the frame itself, which waits for the GPU to release the frame slot. The GX
  // worker's texture loads waited there 26% of the time in Eden's menus, holding Aurora's renderer
  // mutex, so the frame worker's seal waited behind them (13%).
  static const bool deferOn = !kartpad_opt || kartpad_opt("gpu_upload_defer", 1) != 0;
  if (!deferOn)
    swdk::frame_prewait();
  kd::Lock l(kd::mutex);
  const bool deferred = deferOn && !swdk::R.frameOpen && !swdk::R.synchronous;
  if (!deferred) {
    kd::open();
    kd::barrier();
  }
  auto *t = kd::find_texture(dst->texture);
  kd::GpuCheckpoint checkpoint("texture upload", size->width, size->height, size->depthOrArrayLayers);
  auto v = kd::level_view(t, dst->mipLevel);
  uint32_t row = ((size->width + t->blockW - 1) / t->blockW) * t->blockBytes,
           rows = (size->height + t->blockH - 1) / t->blockH, pitch = (row + 255) & ~255u;
  uint32_t inPitch = layout->bytesPerRow == WGPU_COPY_STRIDE_UNDEFINED ? row : layout->bytesPerRow;
  uint32_t inRows =
      layout->rowsPerImage == WGPU_COPY_STRIDE_UNDEFINED ? rows : layout->rowsPerImage;
  auto temp = kd::upload_allocation(uint64_t(pitch) * rows * size->depthOrArrayLayers);
  for (uint32_t z = 0; z < size->depthOrArrayLayers; ++z)
    for (uint32_t y = 0; y < rows; ++y)
      memcpy(temp->mem.cpu + (z * rows + y) * pitch,
             static_cast<const uint8_t *>(data) + layout->offset + (z * inRows + y) * inPitch, row);
  DkCopyBuf b{temp->mem.gpu, pitch, pitch * rows};
  DkImageRect r{dst->origin.x, dst->origin.y, dst->origin.z,
                size->width,   size->height,  size->depthOrArrayLayers};
  ++swdk::g_work.texUploads;
  swdk::g_work.texUploadBytes += uint64_t(row) * rows * size->depthOrArrayLayers;
  if (deferred) {
    // Busy until flush_deferred_uploads records its fence: neither reused from the pool nor retired.
    temp->pending = true;
    temp->pendingAfterSubmit = UINT64_MAX;
    kd::deferredUploads.push_back({kd::keep(dst->texture), temp, dst->mipLevel, b, r});
    checkpoint.finish(true);
    return;
  }
  dkCmdBufCopyBufferToImage(swdk::R.cmd, &b, &v, &r, 0);
  temp->used();
  kd::barrier();
  checkpoint.finish(true);
}
}

namespace kd {
std::vector<DeferredUpload> deferredUploads;

void flush_deferred_uploads() {
  if (deferredUploads.empty())
    return;
  barrier();
  for (auto &u : deferredUploads) {
    auto *t = find_texture(u.texture.Get());
    if (!t || !t->valid)
      continue;
    auto v = level_view(t, u.mip);
    dkCmdBufCopyBufferToImage(swdk::R.cmd, &u.source, &v, &u.rect, 0);
    u.staging->used();
  }
  deferredUploads.clear();
  barrier();
}
} // namespace kd
