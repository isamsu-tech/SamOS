#pragma once

// Borrowed synchronous callback: no allocation and no lifetime beyond the operation.
struct CancelCheck {
  void* context = nullptr;
  bool (*requested)(void*) = nullptr;
  bool isCancelled() const { return requested && requested(context); }
  explicit operator bool() const { return requested != nullptr; }
};

// Borrowed synchronous progress callback for long first-open indexing:
// reports 0-100 at stage boundaries and inside long scans; returning
// false cancels the build (which must leave no valid cache behind).
// Implementations must latch: once cancelled, keep returning false.
struct LoadProgress {
  void* context = nullptr;
  bool (*report)(void* context, int percent) = nullptr;
  bool reportPercent(const int percent) const { return !report || report(context, percent); }
};
