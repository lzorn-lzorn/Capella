// =============================================================================
//  Main.cpp —— Capella Zig/WASM 脚本沙箱完整演示
//
//  流水线(一次启动走完全程):
//   1. infra::reflect 引导          —— 排空静态注册队列, declare/define/resolve
//   2. 注册演示自由函数模块          —— demo_math / demo_str / demo_log
//   3. WasmHostABI::bake()          —— 反射 → C ABI 映射表 + 句柄表 + thunk 符号
//   4. 生成 script/binding/capella.zig —— 与宿主同一数据源的 Zig 绑定文本
//   5. Zig 工具链                     —— `zig build --prefix script/wasm`
//                                        (script/src/*.zig → 字节码缓存)
//   6. WAMR                           —— 加载字节码, 注入 native 符号, 调 _start
//   7. 宿主侧断言                     —— 校验脚本对宿主对象的真实副作用
//
//  用法:
//     build\sandbox.exe                       运行全部脚本
//     build\sandbox.exe demo_engine           只运行 demo_engine
//     build\sandbox.exe --list-apis           打印烘焙出的 API 表
//     build\sandbox.exe --no-compile          跳过 zig 编译(用已缓存字节码)
//     build\sandbox.exe --zig E:\...\zig.exe  指定编译器
// =============================================================================

#include <infra/reflect/Reflect.hpp>

#include <sandbox/DemoApi.hpp>
#include <sandbox/WasmEngine.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace capella;
using namespace capella::demo;

namespace {

// 宿主拥有的引擎对象(经 installGlobal 注入, shared_ptr 保活)
std::shared_ptr<Engine> g_engine;

void registerDemoModules() {
    // v2 写法: 名字由标识符自动派生(与符号合一, 不可能漂移)。
    // 注: 一参形式要求函数名在当前作用域可见 —— 跨命名空间时经 using 引入,
    // 或退回旧式三参写法(见下方 demo_log)。
    using mathfn::clamp;
    using mathfn::lerp;
    using mathfn::factorial;
    using strfn::concat;
    using strfn::repeat;
    using strfn::upper;
    const double Scale = 2.5;   // 被捕获的宿主状态(lambda 注册期拷贝)
    registerWasmModule(
        "capella::demo", "demo_math",
        FUNCTION(clamp),
        FUNCTION(lerp),
        FUNCTION(factorial),
        // lambda 条目: 签名/返回/noexcept 全部从闭包类型自动萃取, 无需手写
        LAMBDA("scaledBy", [Scale](double X) noexcept { return X * Scale; }));
    registerWasmModule(
        "capella::demo", "demo_str",
        FUNCTION(concat),
        FUNCTION(repeat),
        FUNCTION(upper));
    registerWasmModule(
        "capella::demo", "demo_log",
        // 3 参形式: 显式名 + 全限定指针(无需 using 引入)
        FUNCTION("logMessage", &logMessage, FN_PARAMS()));
    // 同名模块消歧演示: capella::other::demo_math 与 capella::demo::demo_math
    // 短名相同、命名空间不同 —— 注册表按限定名区分, Zig 侧生成 other.demo_math
    registerWasmModule(
        "capella::other", "demo_math",
        FUNCTION("negate", &capella::other::negate, FN_PARAMS()));
}

void writeFileIfChanged(const fs::path &Path, std::string_view Content) {
    std::ifstream In(Path, std::ios::binary);
    std::string Old(std::istreambuf_iterator<char>(In), {});
    if (Old == Content)
        return;
    std::error_code EC;
    fs::create_directories(Path.parent_path(), EC);
    std::ofstream Out(Path, std::ios::binary | std::ios::trunc);
    Out.write(Content.data(), static_cast<std::streamsize>(Content.size()));
}

void section(const char *Title) {
    std::printf("\n==== %s ====\n", Title);
}

} // namespace

int main(int Argc, char **Argv) {
    // ── 参数 ──
    std::string ZigCli;
    bool NoCompile = false;
    bool ListApis = false;
    std::set<std::string> Only;
    for (int I = 1; I < Argc; ++I) {
        const std::string_view A = Argv[I];
        if (A == "--zig" && I + 1 < Argc) {
            ZigCli = Argv[++I];
        } else if (A == "--no-compile") {
            NoCompile = true;
        } else if (A == "--list-apis") {
            ListApis = true;
        } else if (A == "-h" || A == "--help") {
            std::printf("usage: sandbox.exe [--zig path] [--no-compile] "
                        "[--list-apis] [script ...]\n");
            return 0;
        } else {
            Only.insert(std::string{A});
        }
    }

    // ── 1. 反射引导 ──
    section("reflect bootstrap");
    infra::ResolveReport Report = infra::TypeRegistry::instance().bootstrap();
    std::printf("published types: %zu (epoch %llu)\n", Report.Published.size(),
                static_cast<unsigned long long>(Report.Epoch));
    for (const infra::TypeMeta *M : Report.Published) {
        if (!M->ValidationErrors.empty())
            std::printf("  [validation] %s: %s\n", M->Id.QualifiedName.c_str(),
                        M->ValidationErrors.front().c_str());
    }

    // ── 2. 演示模块 ──
    registerDemoModules();

    // 底层消歧验证: 不同命名空间的同名模块按限定名区分(与 C++ namespace 语义一致)
    {
        const infra::ModuleMeta *M1 =
            infra::TypeRegistry::instance().findModuleQualified("capella::demo::demo_math");
        const infra::ModuleMeta *M2 =
            infra::TypeRegistry::instance().findModuleQualified("capella::other::demo_math");
        std::printf("[info] module disambiguation: demo::demo_math=%zu fn(s), "
                    "other::demo_math=%zu fn(s)\n",
                    M1 ? M1->Functions.size() : 0, M2 ? M2->Functions.size() : 0);
    }

    // ── 3. 宿主对象 ──
    g_engine = std::make_shared<Engine>("capella-demo");
    g_engine->spawn("sentry", 80.0f);

    // ── 4. 烘焙 Host ABI(反射 → C API + Zig 绑定文本) ──
    section("host abi bake");
    WasmHostABI &Abi = WasmHostABI::current();
    Abi.installGlobal("engine", infra::metaOf<Engine>(), g_engine.get(), g_engine);
    std::printf("%s\n", Abi.bake().c_str());
    if (ListApis) {
        for (const ApiEntry &E : Abi.apis())
            std::printf("  [%3u] %-28s %s\n", E.Id, E.Name.c_str(), E.Doc.c_str());
    }

    // ── 5. 生成 Zig 绑定 + 构建脚本(同一数据源/同一宿主驱动) ──
    section("generate zig bindings");
    const fs::path ScriptDir = "script";
    const fs::path BindingFile = ScriptDir / "binding" / "capella.zig";
    writeFileIfChanged(BindingFile, Abi.zigSource());
    std::printf("wrote %s (%zu bytes)\n", BindingFile.string().c_str(),
                Abi.zigSource().size());
    const fs::path BuildZigFile = ScriptDir / "build.zig";
    const std::string BuildZig = ZigToolchain::generateBuildZig(ScriptDir);
    writeFileIfChanged(BuildZigFile, BuildZig);
    std::printf("wrote %s (%zu bytes)\n", BuildZigFile.string().c_str(),
                BuildZig.size());

    // ── 6. Zig 编译(字节码缓存 script/wasm) ──
    section("zig build");
    const fs::path WasmDir = ScriptDir / "wasm";
    const std::string Zig = ZigToolchain::findZig(ZigCli);
    if (Zig.empty()) {
        std::printf("[warn] zig compiler not found (set CAPELLA_ZIG); "
                    "falling back to cached bytecode\n");
    } else {
        std::printf("zig: %s\n", Zig.c_str());
        if (NoCompile) {
            std::printf("[skip] --no-compile\n");
        } else {
            std::string Log;
            if (!ZigToolchain::compileProject(Zig, ScriptDir, WasmDir, Log)) {
                std::printf("[error] zig build failed:\n%s\n", Log.c_str());
                if (ZigToolchain::listWasmArtifacts(WasmDir).empty())
                    return 1;
                std::printf("[warn] using stale cached bytecode\n");
            } else {
                std::printf("zig build ok\n");
            }
        }
    }

    // ── 7. WAMR 运行 ──
    section("wasm runtime");
    WasmRuntime Runtime(Abi);
    std::string Err;
    if (!Runtime.init(Err)) {
        std::printf("[fatal] %s\n", Err.c_str());
        return 1;
    }

    size_t Ran = 0, Failed = 0;
    for (const fs::path &Wasm : ZigToolchain::listWasmArtifacts(WasmDir)) {
        const std::string Stem = Wasm.stem().string();
        if (!Only.empty() && !Only.contains(Stem))
            continue;
        std::printf("\n-------- [script] %s --------\n", Stem.c_str());
        if (!Runtime.run(Wasm, Err)) {
            std::printf("  [failed] %s\n", Err.c_str());
            ++Failed;
        }
        ++Ran;
    }
    if (Ran == 0)
        std::printf("[warn] no .wasm to run (zig build 或缓存缺失)\n");

    // ── 8. 宿主侧校验(脚本对 C++ 对象的真实副作用) ──
    section("host-side verification");
    bool Ok = true;
    auto Check = [&](bool Cond, const char *What) {
        std::printf("  [%s] %s\n", Cond ? "PASS" : "FAIL", What);
        if (!Cond)
            Ok = false;
    };
    // demo_engine 是否在本次运行集合内
    const bool RanEngine = Only.empty() || Only.contains("demo_engine");
    if (RanEngine) {
        Check(g_engine->count() == 0, "script cleared engine entities via killAll()");
    } else {
        Check(g_engine->count() == 1, "engine untouched (demo_engine not run)");
    }
    Check(g_engine->name() == "capella-demo", "engine identity unchanged");
    Check(g_engine->version() == 42, "static method callable from script");

    // 句柄全部释放(脚本 defer release 生效; 宿主对象保活锚不泄漏)
    Check(Abi.aliveHandles() == 0, "all script handles released (0 alive)");

    // 脚本对宿主对象的写入真实可见: 脚本运行后引擎仍可正常使用
    g_engine->spawn("post-script", 10.0f);
    Check(g_engine->find("post-script") != nullptr, "engine reusable after scripts");

    // 错误通道: 宿主侧也能读到脚本触发的最后一次错误
    std::printf("  [info] last script-side error: [%s]\n", Abi.lastError().c_str());

    section("summary");
    std::printf("%s — %zu script(s) ran, %zu failed, %u APIs baked\n",
                Ok ? "ALL GOOD" : "VERIFY FAILED", Ran, Failed,
                static_cast<unsigned>(Abi.apis().size()));
    return Ok && Failed == 0 ? 0 : 2;
}
