#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <print>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>

#include <fe/cli.h>
#include <fe/term.h>
#include <fe/utf8.h>
#include <lsp/io/stream.h>
#include <lsp/server_endpoint.h>

#include "compiler.h"

using namespace mim;
namespace fs = std::filesystem;

namespace {

// Keep the original stdout exclusively for JSON-RPC, including during
// background compilation and plugin initialization.
class ProtocolStream final : public lsp::io::Stream {
public:
  ProtocolStream() {
    const int saved = dup(fileno(stdout));
    if (saved < 0) {
      throw std::system_error(errno, std::generic_category(), "saving stdout");
    }
    output_.reset(fdopen(saved, "wb"));
    if (!output_) {
      const auto error = errno;
      close(saved);
      throw std::system_error(error, std::generic_category(),
                              "opening protocol stream");
    }
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) < 0 ||
        _setmode(saved, _O_BINARY) < 0) {
      throw std::system_error(errno, std::generic_category(),
                              "setting binary mode");
    }
#endif
    if (dup2(fileno(stderr), fileno(stdout)) < 0) {
      throw std::system_error(errno, std::generic_category(),
                              "redirecting stdout");
    }
    std::cout.rdbuf(std::cerr.rdbuf());
  }

  void read(char *buffer, size_t size) override {
    if (std::fread(buffer, 1, size, stdin) != size && std::ferror(stdin) != 0) {
      throw lsp::io::Error(std::generic_category().message(errno));
    }
  }

  void write(const char *buffer, size_t size) override {
    if (std::fwrite(buffer, 1, size, output_.get()) != size ||
        std::fflush(output_.get()) != 0) {
      throw lsp::io::Error(std::generic_category().message(errno));
    }
  }

private:
#ifdef _WIN32
  static int dup(int fd) { return _dup(fd); }
  static int dup2(int from, int to) { return _dup2(from, to); }
  static int close(int fd) { return _close(fd); }
  static int fileno(FILE *file) { return _fileno(file); }
  static FILE *fdopen(int fd, const char *mode) { return _fdopen(fd, mode); }
#endif
  std::unique_ptr<FILE, decltype(&std::fclose)> output_{nullptr, &std::fclose};
};

struct ScratchDir {
  ScratchDir() {
    const auto base = fs::absolute(fs::temp_directory_path());
    for (;;) {
      path = base /
             ("mim-lsp-" +
              std::to_string(
                  std::chrono::steady_clock::now().time_since_epoch().count()));
      if (fs::create_directory(path)) {
        return;
      }
    }
  }
  ScratchDir(const ScratchDir &) = delete;
  ScratchDir &operator=(const ScratchDir &) = delete;
  ScratchDir(ScratchDir &&) = delete;
  ScratchDir &operator=(ScratchDir &&) = delete;
  ~ScratchDir() {
    std::error_code error;
    fs::remove_all(path, error);
  }
  fs::path path;
};

fs::path workspace_root(const lsp::InitializeParams &params) {
  if (!params.rootUri.isNull() && params.rootUri->isFileUri()) {
    return params.rootUri->fsPath();
  }
  if (params.rootPath && !params.rootPath->isNull()) {
    return params.rootPath->value();
  }
  return {};
}

size_t byte_offset(std::string_view text, lsp::Position pos,
                   lsp::PositionEncodingKind encoding) {
  std::string_view::size_type line_start = 0;
  for (auto line = pos.line; line != 0; --line) {
    const auto newline = text.find('\n', line_start);
    if (newline == std::string_view::npos) {
      return text.size();
    }
    line_start = newline + 1;
  }
  const auto newline = text.find('\n', line_start);
  const auto line = text.substr(line_start, newline == std::string_view::npos
                                                ? newline
                                                : newline - line_start);

  if (encoding == lsp::PositionEncodingKind::UTF8) {
    return line_start + std::min<size_t>(pos.character, line.size());
  }
  size_t byte_col = 0;
  for (auto remaining = pos.character;
       remaining != 0 && byte_col < line.size();) {
    const auto cost = utf16_cost(fe::utf8::decode(line, byte_col));
    if (cost > remaining) {
      break; // Never split a surrogate pair.
    }
    remaining -= cost;
  }
  return line_start + byte_col;
}

void apply_change(std::string &text,
                  const lsp::TextDocumentContentChangeEvent &change,
                  lsp::PositionEncodingKind encoding) {
  if (const auto *partial =
          std::get_if<lsp::TextDocumentContentChangePartial>(&change)) {
    const auto start = byte_offset(text, partial->range.start, encoding);
    const auto end = byte_offset(text, partial->range.end, encoding);
    if (start <= end) {
      text.replace(start, end - start, partial->text);
      return;
    }
    std::cerr << "mim-lsp: ignoring change with malformed range; the buffer "
                 "may be stale\n";
    return;
  }
  text = std::get<lsp::TextDocumentContentChangeWholeDocument>(change).text;
}

class Server {
public:
  Server(CompileOptions options, ProtocolStream &stream)
      : options_(std::move(options)), endpoint_(stream) {
    endpoint_.onInitialize(
        [this](const lsp::InitializeParams &params) -> lsp::InitializeResult {
          root_ = workspace_root(params);
          if (const auto &general = params.capabilities.general;
              general && general->positionEncodings &&
              std::ranges::contains(
                  *general->positionEncodings, lsp::PositionEncodingKind::UTF8,
                  [](const auto &encoding) { return encoding.index(); })) {
            position_encoding_ = lsp::PositionEncodingKind::UTF8;
          }
          return {
              .capabilities =
                  {
                      .positionEncoding = position_encoding_,
                      .textDocumentSync =
                          lsp::TextDocumentSyncOptions{
                              .openClose = true,
                              .change = lsp::TextDocumentSyncKind::Incremental,
                              .save = true,
                          },
                  },
              .serverInfo =
                  lsp::ServerInfo{
                      .name = "mim-lsp",
                      .version = MIM_LSP_VERSION,
                  },
          };
        });
    endpoint_.onInitialized(
        [this](const lsp::InitializedParams &) { schedule(); });
    endpoint_.onTextDocumentDidOpen(
        [this](const lsp::DidOpenTextDocumentParams &params) {
          const auto &document = params.textDocument.uri;
          if (!document.isFileUri()) {
            return;
          }
          {
            const std::scoped_lock lock(mutex_);
            buffers_.insert_or_assign(document.toString(),
                                      params.textDocument.text);
          }
          // Pin the first opened `.mim` file as entry point when none was
          // passed on the command line.
          if (options_.input.empty()) {
            if (fs::path(document.fsPath()).extension() != ".mim") {
              return;
            }
            options_.input =
                fs::absolute(document.fsPath()).lexically_normal().string();
          }
          schedule();
        });
    endpoint_.onTextDocumentDidChange(
        [this](const lsp::DidChangeTextDocumentParams &params) {
          if (!params.textDocument.uri.isFileUri() ||
              params.contentChanges.empty()) {
            return;
          }
          {
            const std::scoped_lock lock(mutex_);
            auto &buffer =
                buffers_.try_emplace(params.textDocument.uri.toString())
                    .first->second;
            for (const auto &change : params.contentChanges) {
              apply_change(buffer, change, position_encoding_);
            }
          }
          schedule();
        });
    endpoint_.onTextDocumentDidSave(
        [this](const lsp::DidSaveTextDocumentParams &params) {
          // Clients expect fresh diagnostics after a save.
          if (params.textDocument.uri.isFileUri()) {
            flush();
          }
        });
    endpoint_.onTextDocumentDidClose(
        [this](const lsp::DidCloseTextDocumentParams &params) {
          {
            const std::scoped_lock lock(mutex_);
            buffers_.erase(params.textDocument.uri.toString());
          }
          schedule();
        });
    endpoint_.onWorkspaceDidChangeWatchedFiles(
        [this](const lsp::DidChangeWatchedFilesParams &params) {
          // Manifest changes are not tracked in open buffers.
          for (const auto &change : params.changes) {
            if (change.uri.isFileUri() &&
                fs::path(change.uri.fsPath()).filename() == "mim.toml") {
              schedule();
              break;
            }
          }
        });
    endpoint_.onShutdown([this] {
      if (!options_.input.empty()) {
        flush(); // Send pending diagnostics before exit.
      }
      return lsp::ShutdownResult{};
    });
    endpoint_.onExit([] {});

    // Safe to start here; no compile can run before the message loop starts.
    worker_ = std::jthread(
        [this](const std::stop_token &stop) { compile_loop(stop); });
  }

  void run() { endpoint_.runMessageLoop(); }

private:
  void schedule() {
    if (options_.input.empty()) {
      return;
    }
    {
      const std::scoped_lock lock(mutex_);
      ++requested_version_;
      compile_deadline_ = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(options_.debounce);
    }
    work_changed_.notify_one();
  }

  // Skip waiting when nothing is queued, or the wait hangs.
  void flush() {
    std::unique_lock lock(mutex_);
    if (completed_version_ >= requested_version_) {
      return;
    }
    compile_deadline_ = std::chrono::steady_clock::now();
    const auto scheduled_version = requested_version_;
    work_changed_.notify_one(); // Wake the worker in case it sleeps with a
                                // stale deadline.
    work_changed_.wait(lock, [this, scheduled_version] {
      return completed_version_ >= scheduled_version;
    });
  }

  void compile_loop(const std::stop_token &stop) {
    std::unique_lock lock(mutex_);
    while (!stop.stop_requested()) {
      if (!work_changed_.wait(lock, stop, [this] {
            return requested_version_ != completed_version_;
          })) {
        return;
      }
      const auto scheduled_version = requested_version_;
      if (work_changed_.wait_until(
              lock, stop, compile_deadline_, [this, scheduled_version] {
                return requested_version_ != scheduled_version;
              })) {
        continue;
      }
      if (stop.stop_requested()) {
        return; // Stop requests end wait_until even when the predicate is
                // false.
      }

      const auto buffers = buffers_;
      lock.unlock();
      const auto snapshot = compile_for(buffers, scheduled_version);
      lock.lock();
      // Drop stale results if edits arrived during compilation.
      const auto current = scheduled_version == requested_version_;
      if (current) {
        snapshot_ = snapshot;
      }
      lock.unlock(); // Release the lock before sending notifications.
      if (current) {
        publish(snapshot->diagnostics);
      }
      lock.lock();
      completed_version_ = scheduled_version; // Leave newer requests pending so
                                              // the loop runs again.
      work_changed_.notify_all();
    }
  }

  std::shared_ptr<const Snapshot> compile_for(const BufferMap &buffers,
                                              uint64_t version) {
    auto options = options_;
    if (options.config_path.empty() && !root_.empty()) {
      auto candidate = root_ / "mim.toml";
      auto error = std::error_code();
      // Pass the path on error so the manifest loader reports it.
      if (fs::exists(candidate, error) || error) {
        options.config_path = std::move(candidate);
      }
    }
    return compile(options, position_encoding_, buffers, version);
  }

  void publish(const DiagnosticMap &diagnostics) {
    for (const auto &file : published_) {
      if (!diagnostics.contains(file)) {
        endpoint_.messageHandler()
            .sendNotification<
                lsp::notifications::TextDocumentPublishDiagnostics>(
                {.uri = lsp::Uri::parse(file), .diagnostics = {}});
      }
    }
    published_.clear();
    for (const auto &[file, messages] : diagnostics) {
      endpoint_.messageHandler()
          .sendNotification<lsp::notifications::TextDocumentPublishDiagnostics>(
              {
                  .uri = lsp::Uri::parse(file),
                  .diagnostics = {messages.begin(), messages.end()},
              });
      published_.insert(file);
    }
  }

  // Written only before the first compile; read unlocked by the worker
  // afterwards.
  CompileOptions options_;
  fs::path root_;
  lsp::PositionEncodingKind position_encoding_ =
      lsp::PositionEncodingKind::UTF16;

  fe::StrSet published_; // Worker thread only.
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

} // namespace

int main(int argc, char **argv) { // NOLINT(misc-const-correctness)
  try {
    CompileOptions options;
    std::string config_path;
    bool help = false;
    bool version = false;
    auto cli =
        fe::Cli("mim-lsp", "MimIR language server over stdio.")
            .arg(options.input, "file", "Optional pinned Mim entry-point file.")
            .opt(config_path, "path", "", "--config",
                 "Reads project configuration from <path>.")
            .opt(options.debounce, "milliseconds", "", "--debounce",
                 "Sets the diagnostics debounce delay.")
            .opt(options.optimize, "", "--optimize",
                 "Runs the optimization pipeline and backends.")
            .help(help)
            .opt(version, "-v", "--version",
                 "Displays version info and exits.");
    if (auto error = cli.parse(argc, argv)) {
      fe::throwf<std::invalid_argument>("{}", *error);
    }
    if (options.debounce < 0) {
      fe::throwf<std::invalid_argument>("`--debounce` must be non-negative");
    }
    if (help) {
      cli.help(std::cout);
      return EXIT_SUCCESS;
    }
    if (version) {
      std::println("mim-lsp {}", MIM_LSP_VERSION);
      return EXIT_SUCCESS;
    }
    if (!options.input.empty()) {
      options.input = fs::absolute(options.input).string();
    }
    if (!config_path.empty()) {
      options.config_path = fs::absolute(config_path);
    }
    fe::term::set_mode(fe::term::Mode::Never);
    ProtocolStream stream;
    const ScratchDir scratch;
    options.base_cwd = fs::current_path();
    options.scratch_dir = scratch.path;
    auto app = Server(std::move(options), stream);
    app.run();
    return EXIT_SUCCESS;
  } catch (const std::exception &error) {
    std::cerr << "mim-lsp: " << error.what() << '\n';
    return EXIT_FAILURE;
  } catch (...) {
    std::cerr << "mim-lsp: unknown error\n";
    return EXIT_FAILURE;
  }
}
