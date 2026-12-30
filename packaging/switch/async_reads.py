"""Build the NX NtReadFile overlay using the pinned desktop SDK's completion code."""
from pathlib import Path
import sys

original, desktop, output = map(Path, sys.argv[1:])
text, pc = original.read_text(), desktop.read_text()
worker = pc[pc.index("class AsyncReader {"):pc.index("\n}  // namespace", pc.index("class AsyncReader {"))]
job = worker[worker.index("  struct Job"):worker.index("\n  };") + 5]
run = worker[worker.index("  void Run(Job& job)"):worker.index("\n  std::mutex mutex_")]
assert "/*notify_completion=*/false" in run and "job.file->Complete(" in run
assert run.index("iosb->information") < run.index("iosb->status") < run.index("job.file->Complete")
assert run.index("job.file->Complete") < run.index("job.event->Set") < run.index("job.thread->EnqueueApc")
if original == desktop:
    text = text.replace(worker, "")
else:
    # Keep the existing SD latency statistics and delay injection.
    run = run.replace("auto start = std::chrono::steady_clock::now();", "const auto start = NowUs();")
    run = run[:run.index("    TestReadDelay")] + """
    if (int32_t delay = REXCVAR_GET(sa2_io_us_per_kb); delay > 0 && bytes_read)
      std::this_thread::sleep_for(std::chrono::microseconds(uint64_t(delay) * bytes_read / 1024));
    const auto end = NowUs();
    NoteRead(end - start, bytes_read, job.file->path(), job.offset);
    MaybeSummaryIo(end);
""" + run[run.index("    if (job.io_status_block)"):]
# Use an XHostThread so the original XFile::Read can perform memory
# invalidation callbacks. Launch failure falls back before resetting the
# event. Bound the queue and drain it before destroying guest memory.
overlay = """
namespace {
std::atomic<bool> nxTraceReads{};
class NxAsyncReader {
 public:
""" + job + """
  static NxAsyncReader& Get() {
    static NxAsyncReader instance;
    return instance;
  }
  bool Push(Job job) {
    std::unique_lock lock(mutex_);
    if (closing_) return false;
    if (!thread_) {
      object_ref<XHostThread> thread(new XHostThread(REX_KERNEL_STATE(), 128 * 1024, 0,
                                                    [this] { return Main(); }));
      thread->set_name("NG2 File Reads");
      if (XFAILED(thread->Create())) return false;
      thread_ = std::move(thread);
    }
    cv_.wait(lock, [&] { return closing_ || size_ < queue_.size(); });
    if (closing_) return false;
    auto* block = REX_KERNEL_MEMORY()->TranslateVirtual<X_IO_STATUS_BLOCK*>(job.io_status_block);
    block->information = 0;
    block->status = X_STATUS_PENDING;
    if (job.event) job.event->Reset();
    job.file->ResetCompletion();
    queue_[(head_ + size_++) % queue_.size()] = std::move(job);
    lock.unlock();
    cv_.notify_all();
    return true;
  }
  void Drain() {
    {
      std::lock_guard lock(mutex_);
      if (closing_) return;
      closing_ = true;
    }
    cv_.notify_all();
    if (thread_) {
      rex::thread::Wait(thread_->thread(), false, std::chrono::milliseconds::max());
      thread_.reset();
    }
  }
 private:
  int Main() {
    for (;;) {
      Job job;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] { return closing_ || size_; });
        if (!size_) return 0;
        job = std::move(queue_[head_]);
        head_ = (head_ + 1) % queue_.size();
        --size_;
      }
      cv_.notify_all();
      Run(job);
      if (nxTraceReads.load(std::memory_order_relaxed)) {
        ++finished_;
        if (!(finished_ & (finished_ - 1)))
          REXLOG_INFO("NG2 NX async completed={} offset={} requested={}", finished_, job.offset, job.length);
      }
    }
  }
""" + run + """
  std::array<Job, 64> queue_{};
  unsigned head_ = 0, size_ = 0;
  std::mutex mutex_;
  std::condition_variable cv_;
  uint64_t finished_ = 0;\n  bool closing_ = false;
  object_ref<XHostThread> thread_;
};
}  // namespace

extern "C" __attribute__((visibility("default"))) void Ng2TraceFileReads(bool trace) {
  nxTraceReads = trace;
}
extern "C" __attribute__((visibility("default"))) void Ng2DrainFileReads() {
  NxAsyncReader::Get().Drain();
}

"""
entry = text.index("u32 NtReadFile_entry(")
start = text.index("  if (XSUCCEEDED(result)) {", entry)
if original == desktop:
    start = text.index("  // A read the game asked to be asynchronous", entry)
sync = text.index("      // Synchronous.", start)
signal = text.index("      signal_event = true;", sync)
tail = text.index("  if (XFAILED(result) && io_status_block)", signal)
assert "true || file->is_synchronous()" in text[start:sync]
assert "NtReadFileScatter_entry" not in text[start:tail]
branch = """
  // TU3 also reads into stack buffers that it immediately consumes.
  // Only hand off callers with a genuine offset and a completion path.
  if (XSUCCEEDED(result) && !file->is_synchronous() && io_status_block && buffer &&
      byte_offset_ptr && byte_offset <= INT64_MAX && buffer_length &&
#ifndef __SWITCH__
      REXCVAR_GET(async_file_reads) &&
#endif
      (ev || (apc_requested && apc_context))) {
    auto* caller = XThread::GetCurrentThread();
    if (caller && NxAsyncReader::Get().Push(
        {file, ev, retain_object(caller), buffer.guest_address(), uint32_t(buffer_length), byte_offset,
         uint32_t(apc_routine_ptr) & ~1u, apc_context.guest_address(), io_status_block.guest_address()}))
      return X_STATUS_PENDING;
  }
  if (XSUCCEEDED(result)) {
"""
output.write_text("#include <array>\n#include <condition_variable>\n" + text[:entry] + overlay +
                  text[entry:start] + branch + text[sync:signal] +
                  "      signal_event = true;\n  }\n\n" + text[tail:])
