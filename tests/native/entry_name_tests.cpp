#include <doctest.h>

#include <memory>

#include "tools/tool_support.h"

namespace {

using namespace caldril;

// One module whose exports are the given qualified names, in body order.
tools::ModuleGraph exporting(const std::vector<std::vector<std::string>>& names,
                             const std::vector<std::pair<std::string, std::string>>& origins = {}) {
  vm::ModuleImage image;
  const auto text = [&](const std::string& value) {
    image.stringPool.push_back(value);
    return static_cast<uint32_t>(image.stringPool.size() - 1);
  };
  image.moduleNameSid = text("Host");
  for (const auto& path : names) {
    vm::RmodExportedCallable symbol;
    symbol.identity.ownerModuleSid = image.moduleNameSid;
    for (size_t i = 0; i + 1 < path.size(); ++i)
      symbol.identity.namespacePath.push_back(text(path[i]));
    symbol.identity.nameSid = text(path.back());
    symbol.bodyIndex = static_cast<uint32_t>(image.rmodExportedCallables.size());
    image.rmodExportedCallables.push_back(symbol);
    image.functions.emplace_back();
  }
  for (const auto& [library, scope] : origins) {
    const auto row = static_cast<uint32_t>(image.origins.size());
    image.origins.push_back({text(library)});
    for (uint32_t sid = 0; sid < image.stringPool.size(); ++sid)
      if (image.stringPool[sid] == scope)
        image.originByScope.emplace(sid, row);
  }
  for (const auto& symbol : image.rmodExportedCallables) {
    auto& body = image.functions[symbol.bodyIndex];
    body.name = image.stringPool[symbol.identity.nameSid];
    if (const auto* library = image.sourceOrigin(symbol.identity))
      body.originModuleSid = library->nameSid;
  }
  tools::ModuleGraph graph;
  graph.loadResult.program.ownedImages = std::make_shared<const std::vector<vm::ModuleImage>>(1, std::move(image));
  graph.loadResult.images = *graph.loadResult.program.ownedImages;
  return graph;
}

int selected(const tools::ModuleGraph& graph, std::optional<std::string> name, std::string& error) {
  vm::FuncRef entry;
  return tools::findEntryFunction(graph, name, entry, error) ? entry.funcIndex : -1;
}

}  // namespace

// spec: CONTRACT-HOST-004(9)
TEST_CASE("an entry is named exactly, then as a program's export, then alone") {
  const auto graph = exporting({{"a.ts", "run"}, {"b.ts", "run"}, {"b.ts", "only"}, {"only"}, {"entry:run"}, {"c.ts", "last"}});
  std::string error;
  CHECK(selected(graph, "a.ts.run", error) == 0);
  CHECK(selected(graph, "b.ts.run", error) == 1);
  CHECK(selected(graph, "only", error) == 3);
  CHECK(selected(graph, "run", error) == 4);
  CHECK(selected(graph, "last", error) == 5);
  CHECK(selected(graph, "ts.last", error) == -1);
  CHECK(error == "exported entry function not found: ts.last");
}

// spec: CONTRACT-HOST-004(9)
TEST_CASE("a name two exports share is refused with both") {
  const auto graph = exporting({{"a.ts", "run"}, {"b.ts", "run"}});
  std::string error;
  CHECK(selected(graph, "run", error) == -1);
  CHECK(error == "entry function 'run' is ambiguous: 'a.ts.run', 'b.ts.run'");
}

// spec: RMOD-ORIGINS-001(3), CONTRACT-HOST-004(9)
TEST_CASE("a linked export keeps its relative name only when unambiguous") {
  const auto graph = exporting(
      {{"@scope/a/serve.ts", "run"}, {"B/serve.ts", "run"}, {"B/serve.ts", "main"}},
      {{"@scope/a", "@scope/a/serve.ts"}, {"B", "B/serve.ts"}});
  std::string error;
  CHECK(selected(graph, "serve.ts.run", error) == -1);
  CHECK(error == "entry function 'serve.ts.run' is ambiguous: '@scope/a/serve.ts.run', 'B/serve.ts.run'");
  CHECK(selected(graph, "@scope/a/serve.ts.run", error) == 0);
  CHECK(selected(graph, "B/serve.ts.run", error) == 1);
  CHECK(selected(graph, "serve.ts.main", error) == 2);
  CHECK(selected(graph, std::nullopt, error) == -1);
  CHECK(error == "entry function not found: main");
}

// spec: CONTRACT-HOST-004(9)
TEST_CASE("an export of a library runs after the files with provide and its own file") {
  const auto runs = [](const tools::ModuleGraph& graph, uint16_t entry) {
    std::vector<int> found;
    for (const auto run : tools::entryRuns(graph.loadResult.images[0], {0, entry}))
      found.push_back(run.funcIndex);
    return found;
  };
  const auto graph = exporting({{"a.ts", "run:"}, {"a.ts", "f"}, {"b.ts", "f"}, {"a.ts", "N", "f"}, {"<module>", "run:"}});
  CHECK(runs(graph, 1) == std::vector<int>{4, 0});
  CHECK(runs(graph, 2) == std::vector<int>{4});
  CHECK(runs(graph, 3) == std::vector<int>{4, 0});
  CHECK(runs(exporting({{"a.ts", "f"}, {"b.ts", "run:"}}), 0).empty());
  CHECK(runs(exporting({{"entry:f"}}), 0).empty());
}

TEST_CASE("a program's exported main is not its default entry") {
  std::string error;
  CHECK(selected(exporting({{"entry:main"}}), std::nullopt, error) == -1);
  CHECK(selected(exporting({{"entry:main"}, {"App", "main"}}), std::nullopt, error) == 1);
}
