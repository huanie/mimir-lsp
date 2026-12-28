#include "server.h"
#include <algorithm>
#include <fe/utf8.h>
#include <iostream>
#include <lsp/json/json.h>
#include <utility>
#include <variant>

namespace mim {
namespace fs = std::filesystem;
namespace {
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

} // namespace

Server::Server(CompileOptions options, lsp::io::Stream &stream)
    : options_(std::move(options)), endpoint_(stream) {
  endpoint_.onInitialize(
      [this](const lsp::InitializeParams &params) -> lsp::InitializeResult {
        return initialize(params);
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
          // Pin the first opened `.mim` file as entry point when none was
          // passed on the command line.
          if (options_.input.empty()) {
            if (fs::path(document.fsPath()).extension() != ".mim") {
              return;
            }
            options_.input =
                fs::path(document.fsPath()).lexically_normal().string();
          }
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
  endpoint_.onWorkspaceDidChangeConfiguration(
      [this](const lsp::DidChangeConfigurationParams &params) {
        if (configure(params.settings)) {
          schedule();
        }
      });
  endpoint_.onShutdown([this] {
    flush();
    return lsp::ShutdownResult{};
  });
  endpoint_.onExit([] {});

  // Safe to start here; no compile can run before the message loop starts.
  worker_ =
      std::jthread([this](const std::stop_token &stop) { compile_loop(stop); });
}

lsp::InitializeResult Server::initialize(const lsp::InitializeParams &params) {
  root_ = workspace_root(params);
  if (params.initializationOptions) {
    configure(*params.initializationOptions);
  }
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
}

bool Server::configure(const lsp::LSPAny &settings) {
  if (!settings.isObject()) {
    return false;
  }
  const auto *nested = settings.object().find("mim");
  if (nested != nullptr && !nested->isObject()) {
    return false;
  }
  const auto &config = nested != nullptr ? nested->object() : settings.object();
  const std::scoped_lock lock(mutex_);
  const auto previous = options_;
  const auto boolean = [&](std::string_view key, bool &target) {
    if (const auto *value = config.find(key);
        value != nullptr && value->isBoolean()) {
      target = value->boolean();
    }
  };
  boolean("ascii", options_.ascii);
  boolean("forceLoad", options_.force_load);
  boolean("optimize", options_.optimize);
  if (const auto *value = config.find("debounce");
      value != nullptr && value->isInteger() && value->integer() >= 0) {
    options_.debounce = value->integer();
  }
  if (const auto *value = config.find("peFuel");
      value != nullptr && value->isInteger() && value->integer() >= 0) {
    options_.pe_fuel = static_cast<uint32_t>(value->integer());
  }
  const auto &base = root_.empty() ? options_.base_cwd : root_;
  if (const auto *value = config.find("entryPoint");
      value != nullptr && value->isString() && !value->string().empty()) {
    options_.input = (base / value->string()).lexically_normal().string();
  }
  if (const auto *value = config.find("configPath");
      value != nullptr && value->isString()) {
    options_.config_path = value->string().empty()
                               ? fs::path{}
                               : (base / value->string()).lexically_normal();
  }
  return previous != options_;
}

void Server::schedule() {
  {
    const std::scoped_lock lock(mutex_);
    if (options_.input.empty()) {
      return;
    }
    ++requested_version_;
    compile_deadline_ = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(options_.debounce);
  }
  work_changed_.notify_one();
}

// Skip waiting when nothing is queued, or the wait hangs.
void Server::flush() {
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

void Server::compile_loop(const std::stop_token &stop) {
  std::unique_lock lock(mutex_);
  while (!stop.stop_requested()) {
    if (!work_changed_.wait(lock, stop, [this] {
          return requested_version_ != completed_version_;
        })) {
      return;
    }
    const auto scheduled_version = requested_version_;
    const auto deadline = compile_deadline_;
    work_changed_.wait_until(lock, stop, deadline, [this, scheduled_version] {
      return requested_version_ != scheduled_version ||
             std::chrono::steady_clock::now() >= compile_deadline_;
    });
    if (stop.stop_requested()) {
      return;
    }
    if (requested_version_ != scheduled_version) {
      continue;
    }
    auto options = options_;
    const auto buffers = buffers_;
    lock.unlock();
    {
      const auto snapshot =
          compile_for(std::move(options), buffers, scheduled_version);
      lock.lock();
      const auto current = scheduled_version == requested_version_;
      std::shared_ptr<const Snapshot> previous;
      if (current) {
        const std::scoped_lock guard(snapshot_mutex_);
        previous = std::exchange(snapshot_, snapshot);
      }
      lock.unlock();
      if (current) {
        publish(snapshot->diagnostics);
      }
    }
    lock.lock();
    completed_version_ = scheduled_version; // Leave newer requests pending so
                                            // the loop runs again.
    work_changed_.notify_all();
  }
}

std::shared_ptr<const Snapshot> Server::compile_for(CompileOptions options,
                                                    const BufferMap &buffers,
                                                    uint64_t version) const {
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

void Server::publish(const DiagnosticMap &diagnostics) {
  for (const auto &file : published_) {
    if (!diagnostics.contains(file)) {
      endpoint_.messageHandler()
          .sendNotification<lsp::notifications::TextDocumentPublishDiagnostics>(
              {.uri = lsp::Uri::parse(file), .diagnostics = {}});
    }
  }
  published_.clear();
  for (const auto &[file, messages] : diagnostics) {
    endpoint_.messageHandler()
        .sendNotification<lsp::notifications::TextDocumentPublishDiagnostics>({
            .uri = lsp::Uri::parse(file),
            .diagnostics = {messages.begin(), messages.end()},
        });
    published_.insert(file);
  }
}

} // namespace mim
