#include <cassert>
#include <cstddef>
#include <cstdint>

#include <filesystem>
#include <format>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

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

class ScopedCwd {
public:
  explicit ScopedCwd(const fs::path &path) : previous_(fs::current_path()) {
    fs::current_path(path);
  }
  ScopedCwd(const ScopedCwd &) = delete;
  ScopedCwd &operator=(const ScopedCwd &) = delete;
  ScopedCwd(ScopedCwd &&) = delete;
  ScopedCwd &operator=(ScopedCwd &&) = delete;
  ~ScopedCwd() {
    std::error_code error;
    fs::current_path(previous_, error);
    if (error) {
      std::cerr << "mim-lsp: cannot restore working directory: "
                << error.message() << '\n';
    }
  }

private:
  fs::path previous_;
};

lsp::DocumentUri uri(const fs::path &path, const fs::path &base_cwd) {
  return lsp::Uri::fileUriFromPath((path.is_absolute() ? path : base_cwd / path)
                                       .lexically_normal()
                                       .generic_string());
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
                       const Snapshot &snapshot) {
  if (loc && loc.src != nullptr) {
    return {
        .uri = uri(loc.src->path(), snapshot.base_cwd),
        .range =
            {
                .start = position(*loc.src, loc.begin, snapshot.encoding),
                .end = position(*loc.src, loc.end, snapshot.encoding),
            },
    };
  }
  return {.uri = fallback, .range = {}};
}

class DiagnosticSink : public Diag {
public:
  DiagnosticSink(Snapshot &snapshot, lsp::DocumentUri fallback)
      : Diag(snapshot.driver), snapshot_(snapshot),
        fallback_(std::move(fallback)) {}

  void header(std::ostream & /*stream*/, Loc loc, Tag tag,
              std::string_view str) const override {
    const auto diag_loc = location(loc, fallback_, snapshot_);
    auto &diagnostic =
        snapshot_.diagnostics.try_emplace(diag_loc.uri.toString())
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
          location(loc, current_uri_, snapshot_), lsp::String(str));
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
  Snapshot &snapshot_;
  lsp::DocumentUri fallback_;
  mutable lsp::Diagnostic *current_ = nullptr;
  mutable lsp::DocumentUri current_uri_;
};

} // namespace

std::shared_ptr<const Snapshot> compile(const CompileOptions &options,
                                        lsp::PositionEncodingKind encoding,
                                        const BufferMap &buffers,
                                        uint64_t version) {
  auto snapshot = std::make_shared<Snapshot>();
  snapshot->base_cwd = options.base_cwd;
  snapshot->encoding = encoding;
  snapshot->version = version;
  auto &driver = snapshot->driver;
  auto &ast = snapshot->ast;
  driver.flags().ascii = options.ascii;
  driver.flags().pe_fuel = options.pe_fuel;
  driver.flags().force_load = options.force_load;
  const auto fallback = uri(options.input, options.base_cwd);
  auto prev_diag =
      driver.diag(std::make_unique<DiagnosticSink>(*snapshot, fallback));
  driver.log().set(&std::cerr);
  const auto report_error = [&](std::string message) {
    snapshot->diagnostics.try_emplace(fallback.toString())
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
    auto parser = ast::Parser(ast);
    snapshot->root_file =
        parser.import_main(options.input, manifest.plugins, nullptr);
    if (snapshot->root_file == nullptr) {
      ast.error().ack();
      fe::throwf("could not read file `{}`", options.input);
    }
    snapshot->root_file->bind(ast);
#if MIM_VER_MAJOR == 0 && MIM_VER_MINOR < 7
    // MimIR 0.6 aborts on unresolved paths. Keep the bound tree for queries.
    if (ast.error().ok()) {
      snapshot->root_file->emit(ast);
    }
#else
    snapshot->root_file->emit(ast);
#endif
    if (options.optimize && ast.error().ok()) {
      const ScopedCwd cwd(options.scratch_dir);
      optimize(world);
    }
  } catch (const Error::Bail &bail) {
    // Diagnostics are in the sink.
    static_cast<void>(bail);
  } catch (const std::exception &error) {
    report_error(error.what());
  } catch (...) {
    report_error("unknown compiler exception");
  }
  driver.error().report();
  driver.diag(std::move(prev_diag));
  return snapshot;
}

} // namespace mim
