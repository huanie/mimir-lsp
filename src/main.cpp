#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>

#include <filesystem>
#include <iostream>
#include <memory>
#include <print>
#include <string>
#include <system_error>
#include <utility>

#include <fe/cli.h>
#include <fe/term.h>
#include <lsp/io/stream.h>

#include "server.h"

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
