#ifndef MIM_LSP_COMPILER_H
#define MIM_LSP_COMPILER_H

#include <filesystem>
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
  int debounce = 300;
  bool optimize = false;
};

using DiagnosticMap = fe::StrMap<fe::Vector<lsp::Diagnostic>>;
using BufferMap = fe::StrMap<std::string>;

DiagnosticMap compile(const CompileOptions &options,
                      lsp::PositionEncodingKind encoding,
                      const BufferMap &buffers);

} // namespace mim

#endif // MIM_LSP_COMPILER_H
