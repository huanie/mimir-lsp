#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <chrono>
#include <condition_variable>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>

#include <doctest/doctest.h>
#include <fe/vector.h>
#include <lsp/client_endpoint.h>
#include <lsp/io/stream.h>
#include <lsp/process.h>
#include <lsp/types.h>

namespace {

struct TestClient {
  explicit TestClient(const std::filesystem::path &path,
                      const lsp::Process::ArgList &args = {},
                      lsp::LSPAny settings = {})
      : process(lsp::Process::start(MIM_LSP_PATH, args)),
        endpoint(process.stdIO()),
        reader([this] { endpoint.runMessageLoop(); }) {
    endpoint.onTextDocumentPublishDiagnostics([this](auto &&params) {
      const std::scoped_lock lock(mutex);
      publications.push_back(std::forward<decltype(params)>(params));
      ready.notify_all();
    });
    lsp::InitializeParams params;
    params.processId = lsp::Process::currentProcessId();
    params.rootUri = lsp::Uri::fileUriFromPath(path.parent_path().string());
    params.initializationOptions = std::move(settings);
    init = endpoint.initialize(params).get();
    endpoint.initialized({});
  }

  TestClient(const TestClient &) = delete;
  TestClient &operator=(const TestClient &) = delete;
  TestClient(TestClient &&) = delete;
  TestClient &operator=(TestClient &&) = delete;

  ~TestClient() {
    try {
      static_cast<void>(endpoint.shutdown().get());
    } catch (const std::exception &error) {
      std::cerr << "mim-lsp-test: shutdown failed: " << error.what() << '\n';
    } catch (...) {
      std::cerr << "mim-lsp-test: shutdown failed\n";
    }
    endpoint.exit();
    if (reader.joinable()) {
      reader.join();
    }
    process.wait();
  }

  auto wait_for(size_t count) -> fe::Vector<
      lsp::notifications::TextDocumentPublishDiagnostics::Params> {
    std::unique_lock lock(mutex);
    REQUIRE(ready.wait_for(lock, std::chrono::seconds(10),
                           [&] { return publications.size() >= count; }));
    return publications;
  }

  lsp::Process process;
  lsp::ClientEndpoint endpoint;
  lsp::InitializeResult init;
  std::thread reader;
  std::mutex mutex;
  std::condition_variable ready;
  fe::Vector<lsp::notifications::TextDocumentPublishDiagnostics::Params>
      publications;
};

struct TempDir {
  TempDir()
      : path(std::filesystem::temp_directory_path() /
             ("mim-lsp-" + std::to_string(std::chrono::steady_clock::now()
                                              .time_since_epoch()
                                              .count()))) {
    std::filesystem::create_directories(path);
  }
  TempDir(const TempDir &) = delete;
  TempDir &operator=(const TempDir &) = delete;
  TempDir(TempDir &&) = delete;
  TempDir &operator=(TempDir &&) = delete;
  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }
  std::filesystem::path path;
};

} // namespace

TEST_CASE("LSP publishes diagnostics for open buffers") {
  const TempDir tmp;
  const auto path = tmp.path / "main.mim";
  std::ofstream(path) << "let x = 1;\n";
  const auto uri = lsp::Uri::fileUriFromPath(path.string());
  TestClient client(path);

  client.endpoint.textDocumentDidOpen({
      .textDocument =
          {
              .uri = uri,
              .languageId = lsp::String("mim"),
              .version = 1,
              .text = "let x = missing;\n",
          },
  });
  auto publications = client.wait_for(1);
  REQUIRE(publications.at(0).diagnostics.size() == 1);
  CHECK(std::get<lsp::String>(publications.at(0).diagnostics.at(0).message)
            .find("identifier `missing` not found") != lsp::String::npos);
  CHECK(publications.at(0).diagnostics.at(0).source == "mim");

  lsp::DidChangeTextDocumentParams change;
  change.textDocument.uri = uri;
  change.textDocument.version = 2;
  change.contentChanges.emplace_back(
      lsp::TextDocumentContentChangeWholeDocument{.text = ""});
  client.endpoint.textDocumentDidChange(change);
  publications = client.wait_for(2);
  CHECK(publications.at(1).diagnostics.empty());
}

void check_incremental_sync(const lsp::InitializeResult &init) {
  const auto &sync_opt = init.capabilities.textDocumentSync;
  REQUIRE(sync_opt.has_value());
  if (!sync_opt.has_value()) {
    return;
  }
  const auto &sync = std::get<lsp::TextDocumentSyncOptions>(*sync_opt);
  CHECK(sync.openClose == true);
  CHECK(sync.change == lsp::TextDocumentSyncKind::Incremental);
}

TEST_CASE("LSP applies incremental content changes to its buffers") {
  const TempDir tmp;
  const auto path = tmp.path / "main.mim";
  std::ofstream(path) << "let x = 1;\n";
  const auto uri = lsp::Uri::fileUriFromPath(path.string());
  TestClient client(path);

  check_incremental_sync(client.init);

  client.endpoint.textDocumentDidOpen({
      .textDocument =
          {
              .uri = uri,
              .languageId = lsp::String("mim"),
              .version = 1,
              .text = "let x = missing;\nlet y = missing;\n",
          },
  });
  auto publications = client.wait_for(1);
  REQUIRE(publications.at(0).diagnostics.size() == 2);

  // Positions are UTF-16 code units: `missing` spans characters 8..15 on both
  // lines. One notification with two changes, applied in order.
  lsp::DidChangeTextDocumentParams change;
  change.textDocument.uri = uri;
  change.textDocument.version = 2;
  change.contentChanges.emplace_back(lsp::TextDocumentContentChangePartial{
      .range =
          {
              .start = {.line = 0, .character = 8},
              .end = {.line = 0, .character = 15},
          },
      .text = lsp::String("1"),
  });
  change.contentChanges.emplace_back(lsp::TextDocumentContentChangePartial{
      .range =
          {
              .start = {.line = 1, .character = 8},
              .end = {.line = 1, .character = 15},
          },
      .text = lsp::String("2"),
  });
  client.endpoint.textDocumentDidChange(change);
  publications = client.wait_for(2);
  CHECK(publications.at(1).diagnostics.empty());

  // A zero-width range inserts text: `let x = 1;` becomes `let x = missing1;`.
  change.textDocument.version = 3;
  change.contentChanges.clear();
  change.contentChanges.emplace_back(lsp::TextDocumentContentChangePartial{
      .range =
          {
              .start = {.line = 0, .character = 8},
              .end = {.line = 0, .character = 8},
          },
      .text = lsp::String("missing"),
  });
  client.endpoint.textDocumentDidChange(change);
  publications = client.wait_for(3);
  REQUIRE(publications.at(2).diagnostics.size() == 1);
  CHECK(std::get<lsp::String>(publications.at(2).diagnostics.at(0).message)
            .find("identifier `missing1` not found") != lsp::String::npos);

  // And the inserted text can be replaced again by its own range.
  change.textDocument.version = 4;
  change.contentChanges.clear();
  change.contentChanges.emplace_back(lsp::TextDocumentContentChangePartial{
      .range =
          {
              .start = {.line = 0, .character = 7},
              .end = {.line = 0, .character = 15},
          },
      .text = lsp::String("1"),
  });
  client.endpoint.textDocumentDidChange(change);
  publications = client.wait_for(4);
  CHECK(publications.at(3).diagnostics.empty());
}

TEST_CASE("LSP loads plugins from installed MimIR") {
  const TempDir tmp;
  const auto path = tmp.path / "main.mim";
  std::ofstream(path) << "plugin core;\n";
  const auto uri = lsp::Uri::fileUriFromPath(path.string());
  TestClient client(path);

  client.endpoint.textDocumentDidOpen({
      .textDocument =
          {
              .uri = uri,
              .languageId = lsp::String("mim"),
              .version = 1,
              .text = "plugin core;\nlet x: I32 = missing;\n",
          },
  });
  auto publications = client.wait_for(1);
  REQUIRE(publications.at(0).diagnostics.size() == 1);
  CHECK(std::get<lsp::String>(publications.at(0).diagnostics.at(0).message)
            .find("identifier `missing` not found") != lsp::String::npos);

  lsp::DidChangeTextDocumentParams change;
  change.textDocument.uri = uri;
  change.textDocument.version = 2;
  change.contentChanges.emplace_back(
      lsp::TextDocumentContentChangeWholeDocument{
          .text = "plugin core;\nlet x: I32 = 0I32;\n",
      });
  client.endpoint.textDocumentDidChange(change);
  publications = client.wait_for(2);
  CHECK(publications.at(1).diagnostics.empty());
}

TEST_CASE("CLI information goes to stdout") {
  for (const auto &[flag, expected] :
       {std::pair{"--help", "Usage:"}, std::pair{"--version", "mim-lsp "}}) {
    auto process = lsp::Process::start(MIM_LSP_PATH, {flag});
    std::string output;
    try {
      auto &stream = process.stdIO();
      char byte = 0;
      for (;;) {
        stream.read(&byte, 1);
        output.push_back(byte);
      }
    } catch (const lsp::io::Error &error) {
      static_cast<void>(error);
    }
    CHECK(output.contains(expected));
    CHECK((process.wait() == 0));
  }
}

TEST_CASE(
    "LSP resolves initialization and changed settings against the workspace") {
  const TempDir tmp;
  const auto first = tmp.path / "first.mim";
  const auto second = tmp.path / "second.mim";
  std::ofstream(first) << "let x = initial_missing;\n";
  std::ofstream(second) << "let y = changed_missing;\n";
  std::ofstream(tmp.path / "project.toml") << "# project\n";
  using lsp::json::Object;
  TestClient client(first, {},
                    Object{
                        {
                            "mim",
                            Object{
                                {"entryPoint", "first.mim"},
                                {"debounce", 0},
                                {"configPath", "project.toml"},
                            },
                        },
                    });
  auto publications = client.wait_for(1);
  CHECK(publications.at(0).uri == lsp::Uri::fileUriFromPath(first.string()));
  REQUIRE(publications.at(0).diagnostics.size() == 1);
  CHECK(std::get<lsp::String>(publications.at(0).diagnostics.at(0).message)
            .contains("initial_missing"));
  client.endpoint.workspaceDidChangeConfiguration({
      .settings =
          Object{
              {"entryPoint", "second.mim"},
              {"ascii", true},
              {"peFuel", 256},
              {"forceLoad", false},
          },
  });
  publications = client.wait_for(3);
  CHECK(publications.at(1).diagnostics.empty());
  CHECK(publications.at(2).uri == lsp::Uri::fileUriFromPath(second.string()));
  REQUIRE(publications.at(2).diagnostics.size() == 1);
  CHECK(std::get<lsp::String>(publications.at(2).diagnostics.at(0).message)
            .contains("changed_missing"));
}

TEST_CASE("LSP save wakes a worker waiting on a long debounce") {
  const TempDir tmp;
  const auto path = tmp.path / "main.mim";
  std::ofstream(path) << "let x = 1;\n";
  const auto uri = lsp::Uri::fileUriFromPath(path.string());
  TestClient client(path, {"--debounce", "5000"});
  client.endpoint.textDocumentDidOpen({
      .textDocument =
          {
              .uri = uri,
              .languageId = lsp::String("mim"),
              .version = 1,
              .text = "let x = missing;\n",
          },
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto start = std::chrono::steady_clock::now();
  client.endpoint.textDocumentDidSave({.textDocument = {.uri = uri}});
  const auto publications = client.wait_for(1);
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
  CHECK(publications.at(0).diagnostics.size() == 1);
}

TEST_CASE("LSP optimization preserves imported diagnostic URIs and leaves the "
          "workspace clean") {
  const TempDir tmp;
  const auto path = tmp.path / "main.mim";
  const auto dep = tmp.path / "dep.mim";
  std::ofstream(path) << "import \"dep.mim\" as *;\n";
  std::ofstream(dep) << "let x = missing;\n";
  TestClient client(path, {"--optimize", "--debounce", "0", path.string()});
  auto publications = client.wait_for(1);
  const auto uri = lsp::Uri::fileUriFromPath(dep.string());
  CHECK(publications.at(0).uri == uri);
  REQUIRE(publications.at(0).diagnostics.size() == 1);
  const auto &message =
      std::get<lsp::String>(publications.at(0).diagnostics.at(0).message);
  CHECK(message.contains("missing"));
  CHECK_FALSE(message.contains('\033'));
  client.endpoint.textDocumentDidOpen({
      .textDocument =
          {
              .uri = uri,
              .languageId = lsp::String("mim"),
              .version = 1,
              .text = "let x = 1;\n",
          },
  });
  publications = client.wait_for(2);
  CHECK(publications.at(1).diagnostics.empty());
  CHECK(std::ranges::distance(std::filesystem::directory_iterator(tmp.path)) ==
        2);
}
