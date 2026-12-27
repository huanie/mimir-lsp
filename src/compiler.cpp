#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include <filesystem>
#include <format>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <fe/term.h>
#include <fe/utf8.h>

#include "mim/manifest.h"
#include "mim/plugin.h"

#include "mim/ast/ast.h"
#include "mim/ast/parser.h"
#include "mim/phase/optimize.h"

#include "compiler.h"

namespace mim {
namespace fs = std::filesystem;

namespace {

lsp::DocumentUri uri(const fs::path &path) {
  return lsp::Uri::fileUriFromPath(
      fs::absolute(path).lexically_normal().generic_string());
}

/// Source positions are 1-based and count code points; LSP wants 0-based UTF-16
/// (or UTF-8) code units.
lsp::Position position(const fe::Src &src, fe::Pos pos,
                       lsp::PositionEncodingKind encoding) {
  assert(src.contains(pos));
  auto [row, col] = src.rowcol(pos);
  if (row == 0 || col == 0) {
    return {};
  }
  const auto line = src.line(row);

  size_t byte_col = 0;
  uint32_t utf16_col = 0;
  for (auto remaining = col - 1; remaining != 0 && byte_col < line.size();
       --remaining) {
    utf16_col += utf16_cost(fe::utf8::decode(line, byte_col));
  }

  const auto character = encoding == lsp::PositionEncodingKind::UTF8
                             ? static_cast<uint32_t>(byte_col)
                             : utf16_col;
  return {.line = row - 1, .character = character};
}

lsp::Location location(Loc loc, const lsp::DocumentUri &fallback,
                       lsp::PositionEncodingKind encoding) {
  if (loc && loc.src != nullptr) {
    return {
        .uri = uri(loc.src->path()),
        .range =
            {
                .start = position(*loc.src, loc.begin, encoding),
                .end = position(*loc.src, loc.end, encoding),
            },
    };
  }
  return {.uri = fallback, .range = {}};
}

class DiagnosticSink : public Diag {
public:
  DiagnosticSink(const Driver &driver, DiagnosticMap &diagnostics,
                 lsp::DocumentUri fallback, lsp::PositionEncodingKind encoding)
      : Diag(driver), diagnostics_(diagnostics), fallback_(std::move(fallback)),
        encoding_(encoding) {}

  void header(std::ostream & /*stream*/, Loc loc, Tag tag,
              std::string_view str) const override {
    const auto diag_loc = location(loc, fallback_, encoding_);
    auto &diagnostic =
        diagnostics_.try_emplace(diag_loc.uri.toString())
            .first->second.emplace_back(lsp::Diagnostic{
                .range = diag_loc.range,
                .message = std::string(str),
                .severity = tag == Tag::W ? lsp::DiagnosticSeverity::Warning
                                          : lsp::DiagnosticSeverity::Error,
                .source = lsp::String("mim"),
            });
    current_ = &diagnostic;
    current_uri_ = diag_loc.uri;
  }

  void note(std::ostream & /*stream*/, Loc loc,
            std::string_view str) const override {
    if (current_ != nullptr) {
      if (!current_->relatedInformation) {
        current_->relatedInformation.emplace();
      }
      current_->relatedInformation->emplace_back(
          location(loc, current_uri_, encoding_), lsp::String(str));
      if (!loc || loc.src == nullptr) {
        std::get<lsp::String>(current_->message) +=
            std::format("\n= note: {}", str);
      }
    }
  }

  void snippet(std::ostream & /*stream*/, Loc /*loc*/,
               Tag /*tag*/) const override {}
  void summary(std::ostream & /*stream*/, size_t /*num_errors*/,
               size_t /*num_warnings*/, bool /*show_summary*/) const override {}

private:
  DiagnosticMap &diagnostics_;
  lsp::DocumentUri fallback_;
  lsp::PositionEncodingKind encoding_;
  mutable lsp::Diagnostic *current_ = nullptr;
  mutable lsp::DocumentUri current_uri_;
};

/// LSP owns stdout; redirecting fd 1 catches plugin printf and swapping cout's
/// streambuf catches C++ output.
class RedirectOutput {
public:
  RedirectOutput() : saved_(dup(fileno(stdout))) {
    std::cout.flush();
    static_cast<void>(std::fflush(stdout));
    if (saved_ < 0) {
      throw std::system_error(errno, std::generic_category(), "saving stdout");
    }
    if (dup2(fileno(stderr), fileno(stdout)) < 0) {
      const auto error = errno;
      close(saved_);
      throw std::system_error(error, std::generic_category(),
                              "redirecting stdout");
    }
    previous_ = std::cout.rdbuf(std::cerr.rdbuf());
  }

  RedirectOutput(const RedirectOutput &) = delete;
  RedirectOutput &operator=(const RedirectOutput &) = delete;
  RedirectOutput(RedirectOutput &&) = delete;
  RedirectOutput &operator=(RedirectOutput &&) = delete;

  ~RedirectOutput() {
    std::cout.flush();
    static_cast<void>(std::fflush(stdout));
    dup2(saved_, fileno(stdout));
    close(saved_);
    std::cout.rdbuf(previous_);
  }

private:
#ifdef _WIN32
  static int dup(int fd) { return _dup(fd); }
  static int dup2(int from, int to) { return _dup2(from, to); }
  static int close(int fd) { return _close(fd); }
  static int fileno(FILE *file) { return _fileno(file); }
#endif
  int saved_;
  std::streambuf *previous_ = nullptr;
};

} // namespace

DiagnosticMap compile(const CompileOptions &options,
                      lsp::PositionEncodingKind encoding,
                      const BufferMap &buffers) {
  auto diagnostics = DiagnosticMap();
  auto fallback = uri(options.input);
  const auto output = RedirectOutput();
  const auto mode = fe::term::ScopedMode(
      fe::term::Mode::Never); // diagnostics must not carry ANSI color codes
  auto driver = Driver();
  driver.diag(std::make_unique<DiagnosticSink>(driver, diagnostics, fallback,
                                               encoding));
  driver.log().set(&std::cerr);
  const auto report_error = [&](std::string message) {
    diagnostics.try_emplace(fallback.toString())
        .first->second.push_back({
            .range = {},
            .message = std::move(message),
            .severity = lsp::DiagnosticSeverity::Error,
            .source = lsp::String("mim"),
        });
  };

  try {
    auto manifest = Manifest();
    if (!options.config_path.empty()) {
      manifest = load_manifest(options.config_path);
    }

    for (auto &&path : paths_from_env(Plugin_Path_Env)) {
      driver.add_plugin_path(path);
    }
    for (auto &&path : manifest.plugin_paths) {
      driver.add_plugin_path(path);
    }
    for (auto &&path : paths_from_env(Import_Path_Env)) {
      driver.add_import_path(path);
    }
    for (auto &&path : manifest.import_paths) {
      driver.add_import_path(path);
    }
    for (auto &&path : paths_from_env(Prefix_Path_Env)) {
      driver.add_prefix_path(path);
    }
    for (auto &&path : manifest.prefix_paths) {
      driver.add_prefix_path(path);
    }
    for (auto &&arg : manifest.plugin_args) {
      const auto pos = arg.find(':');
      if (pos == std::string::npos) {
        fe::throwf<std::invalid_argument>(
            "`--plugin-arg` expects `<plugin>:<arg>`, got `{}`", arg);
      }
      driver.add_arg(arg.substr(0, pos), arg.substr(pos + 1));
    }

    auto &world = driver.world();
    for (auto &&[file, text] : buffers) {
      driver.src().add(lsp::Uri::parse(file).fsPath(), text);
    }
    world.set(fs::path(options.input).stem().string());
    auto ast = ast::AST(world);
    auto parser = ast::Parser(ast);
    const auto *file =
        parser.import_main(options.input, manifest.plugins, nullptr);
    if (file == nullptr) {
      ast.error().ack();
      fe::throwf("could not read file `{}`", options.input);
    }
    file->bind(ast);
    ast.error().ack();
    file->compile(ast);
    if (options.optimize) {
      optimize(world);
    } else {
      driver.move_to_library(world);
    }
    driver.error().ack();
  } catch (const Error::Bail &bail) {
    // Diagnostics are in the sink.
    static_cast<void>(bail);
  } catch (const std::exception &error) {
    report_error(error.what());
  } catch (...) {
    report_error("unknown compiler exception");
  }
  driver.error().report();
  return diagnostics;
}

} // namespace mim
