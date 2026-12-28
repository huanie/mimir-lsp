#ifndef MIM_LSP_SERVER_H
#define MIM_LSP_SERVER_H

#include "compiler.h"
#include <chrono>
#include <condition_variable>
#include <lsp/server_endpoint.h>
#include <mutex>
#include <thread>

namespace mim {
class Server {
public:
  Server(CompileOptions options, lsp::io::Stream &stream);
  void run() { endpoint_.runMessageLoop(); }

private:
  lsp::InitializeResult initialize(const lsp::InitializeParams &params);
  bool configure(const lsp::LSPAny &settings);
  void schedule();
  void flush();
  void compile_loop(const std::stop_token &stop);
  std::shared_ptr<const Snapshot> compile_for(CompileOptions options,
                                              const BufferMap &buffers,
                                              uint64_t version) const;
  void publish(const DiagnosticMap &diagnostics);

  CompileOptions options_;
  std::filesystem::path root_;
  lsp::PositionEncodingKind position_encoding_ =
      lsp::PositionEncodingKind::UTF16;

  fe::StrSet published_; // Worker thread only.
  std::mutex snapshot_mutex_;
  std::shared_ptr<const Snapshot> snapshot_;
  BufferMap buffers_; // Guarded by the mutex.
  std::mutex mutex_;
  std::condition_variable_any
      work_changed_; // `_any` to allow waiting on a `std::stop_token`.
  uint64_t requested_version_ = 0, completed_version_ = 0;
  std::chrono::steady_clock::time_point compile_deadline_;

  lsp::ServerEndpoint endpoint_;
  // Declared last so the worker joins before the message loop is destroyed.
  std::jthread worker_;
};

} // namespace mim

#endif // MIM_LSP_SERVER_H
