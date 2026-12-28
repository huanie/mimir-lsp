#ifndef MIM_LSP_COMPILER_H
#define MIM_LSP_COMPILER_H

#include <filesystem>
#include <memory>
#include <mim/ast/ast.h>
#include <mim/driver.h>
#include <string>

#include <fe/hash.h>
#include <fe/utf8.h>
#include <fe/vector.h>
#include <lsp/types.h>

namespace mim {

constexpr uint32_t utf16_cost(char32_t point) noexcept {
  return point != fe::utf8::Invalid && point > 0xffff ? 2 : 1;
}

struct CompileOptions {
  std::string input;
  std::filesystem::path config_path;
  std::filesystem::path base_cwd, scratch_dir;
  bool ascii = false;
  uint32_t pe_fuel = Flags{}.pe_fuel;
  bool force_load = false;
  int debounce = 300;
  bool optimize = false;
  bool operator==(const CompileOptions &) const = default;
};

using DiagnosticMap = fe::StrMap<fe::Vector<lsp::Diagnostic>>;
using BufferMap = fe::StrMap<std::string>;

struct Snapshot {
  Driver driver;
  ast::AST ast{driver.world()};
  const ast::File *root_file = nullptr;
  std::filesystem::path base_cwd;
  lsp::PositionEncodingKind encoding = lsp::PositionEncodingKind::UTF16;
  uint64_t version = 0;
  DiagnosticMap diagnostics;
};

std::shared_ptr<const Snapshot> compile(const CompileOptions &options,
                                        lsp::PositionEncodingKind encoding,
                                        const BufferMap &buffers,
                                        uint64_t version);

} // namespace mim

#endif // MIM_LSP_COMPILER_H
