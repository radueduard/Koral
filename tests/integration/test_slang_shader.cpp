// Integration coverage for the Slang compilation path (slangCompiler.cpp and the
// Slang branch of shader.cpp). Compiles the bundled sample.slang module, which
// `import helpers;` — exercising cross-module resolution across the shader search
// roots. Building a backend shader needs the device, so this runs on the headless
// fixture and skips when none is available.

#include "gpu_fixture.h"

#include "shader.h"
#include "context.h"

#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <string_view>

using kor::Shader;

namespace {

// The stage is auto-detected from each entry point's [shader("...")] attribute,
// so we don't set it and assert the compiler recovered it.
TEST_F(GpuTest, SlangCompilesEntryPointsWithAutoStage) {
    auto vs = Shader::Builder{}
                  .SetLang<Shader::Lang::eSlang>()
                  .SetEntryPoint("sample", "vertexMain")
                  .Build();
    ASSERT_TRUE(vs.Valid()) << vs.Failure()->History();
    EXPECT_EQ(vs->ShaderStage(), Shader::Stage::eVertex);
    EXPECT_EQ(vs->Language(), Shader::Lang::eSlang);
    // sample.slang imports helpers.slang; both should be tracked for hot-reload.
    EXPECT_FALSE(vs->Dependencies().empty());

    auto fs = Shader::Builder{}
                  .SetLang<Shader::Lang::eSlang>()
                  .SetEntryPoint("sample", "fragmentMain")
                  .Build();
    ASSERT_TRUE(fs.Valid()) << fs.Failure()->History();
    EXPECT_EQ(fs->ShaderStage(), Shader::Stage::eFragment);
}

// getOrBuild caches by "module:entry"; a second call returns the same shader.
TEST_F(GpuTest, SlangGetOrBuildCaches) {
    auto first = Shader::Builder{}
                     .SetLang<Shader::Lang::eSlang>()
                     .SetEntryPoint("sample", "vertexMain")
                     .GetOrBuild();
    ASSERT_TRUE(first.Valid()) << first.Failure()->History();

    auto second = Shader::Builder{}
                      .SetLang<Shader::Lang::eSlang>()
                      .SetEntryPoint("sample", "vertexMain")
                      .GetOrBuild();
    ASSERT_TRUE(second.Valid()) << second.Failure()->History();
    EXPECT_EQ(first.Get(), second.Get());   // same cached shader object
}

// The point of the unified builder: the same call shape builds either language. No
// setLang, no kor::ShaderPath, no setStage — path (+ entry point for Slang) is enough.
TEST_F(GpuTest, ShaderBuilderIsIdenticalAcrossLanguages) {
    auto glsl = Shader::Builder{}.SetPath("flatTriangle.vert.glsl").Build();
    ASSERT_TRUE(glsl.Valid()) << glsl.Failure()->History();
    EXPECT_EQ(glsl->Language(), Shader::Lang::eGLSL);   // inferred from ".glsl"
    EXPECT_EQ(glsl->ShaderStage(), Shader::Stage::eVertex); // inferred from ".vert."

    auto slang = Shader::Builder{}.SetPath("sample.slang").SetEntryPoint("vertexMain").Build();
    ASSERT_TRUE(slang.Valid()) << slang.Failure()->History();
    EXPECT_EQ(slang->Language(), Shader::Lang::eSlang);  // inferred from ".slang"
    EXPECT_EQ(slang->ShaderStage(), Shader::Stage::eVertex); // from [shader("vertex")]

    // Explicit setters still override every inference.
    auto forced = Shader::Builder{}
                      .SetLang<Shader::Lang::eGLSL>()
                      .SetStage(Shader::Stage::eFragment)
                      .SetPath(kor::ShaderPath("flatTriangle.frag.glsl"))
                      .Build();
    ASSERT_TRUE(forced.Valid()) << forced.Failure()->History();
    EXPECT_EQ(forced->ShaderStage(), Shader::Stage::eFragment);
}

// getOrBuild derives its cache key from the source, so the no-argument form caches
// correctly for both languages.
TEST_F(GpuTest, ShaderGetOrBuildDefaultsItsIdentifier) {
    auto a = Shader::Builder{}.SetPath("flatTriangle.vert.glsl").GetOrBuild();
    auto b = Shader::Builder{}.SetPath("flatTriangle.vert.glsl").GetOrBuild();
    ASSERT_TRUE(a.Valid()) << a.Failure()->History();
    EXPECT_EQ(a.Get(), b.Get());

    // Two entry points of one Slang module must not collide.
    auto vs = Shader::Builder{}.SetPath("sample.slang").SetEntryPoint("vertexMain").GetOrBuild();
    auto fs = Shader::Builder{}.SetPath("sample.slang").SetEntryPoint("fragmentMain").GetOrBuild();
    ASSERT_TRUE(vs.Valid()) << vs.Failure()->History();
    ASSERT_TRUE(fs.Valid()) << fs.Failure()->History();
    EXPECT_NE(vs.Get(), fs.Get());
    EXPECT_EQ(vs->ShaderStage(), Shader::Stage::eVertex);
    EXPECT_EQ(fs->ShaderStage(), Shader::Stage::eFragment);
}

// Two projects opened one after the other may each have a module of the same name. Each GetOrBuild is of the one its
// search roots find now — not of whichever was built first — and a root asked for first again goes back to the front.
TEST_F(GpuTest, ASlangModuleIsTheOneItsRootsFindNow) {
    const auto base = std::filesystem::temp_directory_path() / "koral-twin-modules";
    const auto write = [&](const char* project, const char* buffer) {
        const auto dir = base / project;
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "twinModule.slang") << "RWStructuredBuffer<float> " << buffer
            << ";\n[shader(\"compute\")]\n[numthreads(1, 1, 1)]\nvoid computeMain() { " << buffer << "[0] = 1.0; }\n";
        return dir;
    };
    const auto first = write("first", "firstBuffer"), second = write("second", "secondBuffer");
    const auto names = [](const Shader& shader) {
        std::string all;
        for (const auto& [set, description] : shader.BlockLayout().descriptorSets)
            for (const auto& [binding, descriptor] : description.descriptors) all += descriptor.name + " ";
        return all;
    };
    const auto build = [] { return Shader::Builder{}.SetEntryPoint("twinModule", "computeMain").GetOrBuild(); };

    Shader::AddSearchPath(first, true);
    const auto a = build();
    ASSERT_TRUE(a.Valid()) << a.Failure()->History();
    EXPECT_NE(names(*a).find("firstBuffer"), std::string::npos) << names(*a);

    Shader::AddSearchPath(second, true);
    const auto b = build();
    ASSERT_TRUE(b.Valid()) << b.Failure()->History();
    EXPECT_NE(names(*b).find("secondBuffer"), std::string::npos) << "the second project's, not the first's: " << names(*b);

    Shader::AddSearchPath(first, true);
    EXPECT_EQ(Shader::SearchPaths().front(), first) << "asked for first again, it is first again";
    const auto again = build();
    ASSERT_TRUE(again.Valid());
    EXPECT_EQ(again.Get(), a.Get()) << "the first's, as it was built";
    std::filesystem::remove_all(base);
}

// A module in a folder is named as Slang's import names it, a dot for each folder — kits.kernel is kits/kernel.slang —
// with no SetLang: the dot is not an extension. Its imports in the folder are found, it is the file its roots find,
// and the shader cache on disk keeps it (a file of the cache's own folder, kits.kernel-<hash>.kslc). The slash spells
// the same module.
TEST_F(GpuTest, ASlangModuleInAFolderIsNamedByItsDots) {
    const auto base = std::filesystem::temp_directory_path() / "koral-module-folders";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base / "kits");
    std::ofstream(base / "kits" / "maths.slang") << "float twice(float x) { return 2.0 * x; }\n";
    std::ofstream(base / "kits" / "kernel.slang") << "import kits.maths;\nRWStructuredBuffer<float> folderBuffer;\n"
        "[shader(\"compute\")]\n[numthreads(1, 1, 1)]\nvoid computeMain() { folderBuffer[0] = twice(1.0); }\n";
    const auto cache = base / "cache";
    const char* before = std::getenv("KORAL_SHADER_CACHE");
    const std::string kept = before ? before : "";
    setenv("KORAL_SHADER_CACHE", cache.c_str(), 1);
    Shader::AddSearchPath(base, true);

    const auto dotted = Shader::Builder{}.SetEntryPoint("kits.kernel", "computeMain").GetOrBuild();
    ASSERT_TRUE(dotted.Valid()) << dotted.Failure()->History();
    EXPECT_EQ(dotted->Language(), Shader::Lang::eSlang);
    EXPECT_EQ(dotted->ShaderStage(), Shader::Stage::eCompute);
    EXPECT_TRUE(std::filesystem::equivalent(dotted->SourcePath(), base / "kits" / "kernel.slang")) << dotted->SourcePath();
    bool importsMaths = false;
    for (const auto& dependency : dotted->Dependencies())
        if (std::error_code ignored; std::filesystem::equivalent(dependency, base / "kits" / "maths.slang", ignored)) importsMaths = true;
    EXPECT_TRUE(importsMaths) << "kits.maths, imported, is what it depends on";

    bool cached = false;
    for (const auto& entry : std::filesystem::directory_iterator(cache))
        if (entry.path().filename().string().starts_with("kits.kernel-")) cached = true;
    EXPECT_TRUE(cached) << "the cache on disk keeps a module of a folder";

    const auto slashed = Shader::Builder{}.SetEntryPoint("kits/kernel", "computeMain").Build();
    ASSERT_TRUE(slashed.Valid()) << slashed.Failure()->History();
    EXPECT_TRUE(std::filesystem::equivalent(slashed->SourcePath(), base / "kits" / "kernel.slang"));

    if (before) setenv("KORAL_SHADER_CACHE", kept.c_str(), 1); else unsetenv("KORAL_SHADER_CACHE");
    std::filesystem::remove_all(base);
}

// A GLSL name with no stage tag is a clear error, not a silent compile as eCompute.
TEST_F(GpuTest, ShaderWithoutAStageTagFailsLoudly) {
    const auto shader = Shader::Builder{}.SetPath("helpers.slang.glsl").Build();
    ASSERT_FALSE(shader.Valid());
    EXPECT_EQ(shader.Failure()->code, kor::ErrorCode::eInvalidArgument);
    EXPECT_NE(shader.Failure()->History().find("infer the shader stage"), std::string::npos);
}

} // namespace
