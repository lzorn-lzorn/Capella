#pragma once
// =============================================================================
//  WasmEngine.hpp —— WAMR 运行时封装 + Zig 工具链
//
//  职责:
//   * WasmRuntime : wasm_runtime_full_init / load / instantiate / 调 _start /
//                   异常报告 / 完整拆解。native 符号表由 WasmHostABI 提供。
//   * ZigToolchain: 定位 zig 编译器; 调用 `zig build --prefix <wasmDir>` 把
//                   script/src/*.zig 编译成 script/wasm/bin/<name>.wasm
//                   (zig 自身缓存保证增量; 找不到编译器则回退到已缓存字节码)。
// =============================================================================

#include <wasm_export.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <sandbox/WasmHost.hpp>

namespace capella {

namespace fs = std::filesystem;

// ───────────────────────── Zig 工具链 ─────────────────────────

class ZigToolchain {
public:
    /** 定位 zig: 命令行参数 > 环境变量 CAPELLA_ZIG > PATH > 已知路径 */
    [[nodiscard]] static std::string findZig(std::string_view CliPath = {}) {
        auto Exists = [](const std::string &P) {
            std::error_code EC;
            return !P.empty() && fs::exists(P, EC);
        };
        if (!CliPath.empty() && Exists(std::string{CliPath}))
            return std::string{CliPath};
        if (const char *Env = std::getenv("CAPELLA_ZIG"); Env && Exists(Env))
            return Env;
        if (const char *Path = std::getenv("PATH")) {
            for (std::string_view Part : splitView(Path, ';')) {
                const std::string Candidate = std::string{Part} + "\\zig.exe";
                if (Exists(Candidate))
                    return Candidate;
            }
        }
        // 已知安装位置兜底
        for (const char *P : {"E:\\zig-x86_64-windows-0.17.0\\zig.exe",
                              "C:\\zig\\zig.exe",
                              "C:\\Program Files\\zig\\zig.exe"}) {
            if (Exists(P))
                return P;
        }
        return {};
    }

    /**
     * @brief 编译 script/ 工程: <zig> build --prefix <wasmPrefix>
     * @param ScriptDir script 目录(含 build.zig)
     * @param WasmPrefix 字节码输出前缀(产物在 <prefix>/bin/<name>.wasm)
     * @param Log 捕获 zig 输出(成功与失败均写入)
     * @return 是否成功
     */
    [[nodiscard]] static bool compileProject(const std::string &Zig, const fs::path &ScriptDir,
                                             const fs::path &WasmPrefix, std::string &Log) {
        if (!fs::exists(ScriptDir / "build.zig")) {
            Log = "script/build.zig not found";
            return false;
        }
        std::error_code EC;
        fs::create_directories(WasmPrefix, EC);

        const fs::path AbsScript = fs::absolute(ScriptDir, EC);
        const fs::path AbsPrefix = fs::absolute(WasmPrefix, EC);
        const fs::path LogFile = AbsPrefix / "_zig_build.log";
        // system() 经 cmd /c 执行: 先切 cwd 再跑 zig build
        std::string Command = "cd /d \"" + AbsScript.string() + "\" && \"" + Zig +
                              "\" build --prefix \"" + AbsPrefix.string() + "\" > \"" +
                              LogFile.string() + "\" 2>&1";
        const int Code = std::system(Command.c_str());
        {
            std::ifstream In(LogFile);
            Log.assign(std::istreambuf_iterator<char>(In), {});
        }
        if (Code != 0) {
            Log += "\n[zig exit code " + std::to_string(Code) + "]";
            return false;
        }
        return true;
    }

    /** 列出 <prefix>/bin/*.wasm(按名排序) */
    [[nodiscard]] static std::vector<fs::path> listWasmArtifacts(const fs::path &WasmPrefix) {
        std::vector<fs::path> Out;
        std::error_code EC;
        const fs::path Bin = WasmPrefix / "bin";
        if (!fs::exists(Bin, EC))
            return Out;
        for (const auto &Entry : fs::directory_iterator(Bin, EC)) {
            if (Entry.path().extension() == ".wasm")
                Out.push_back(Entry.path());
        }
        std::sort(Out.begin(), Out.end());
        return Out;
    }

    /**
     * @brief 扫描 script/src/*.zig 并生成 build.zig(Zig 0.17 的 std.Io 重构后
     *        目录扫描很繁琐, 由宿主生成静态构建脚本更可靠; 新增脚本即生效)
     */
    [[nodiscard]] static std::string generateBuildZig(const fs::path &ScriptDir) {
        std::vector<std::string> Scripts;
        std::error_code EC;
        const fs::path Src = ScriptDir / "src";
        if (fs::exists(Src, EC)) {
            for (const auto &Entry : fs::directory_iterator(Src, EC)) {
                if (Entry.path().extension() == ".zig")
                    Scripts.push_back(Entry.path().filename().string());
            }
            std::sort(Scripts.begin(), Scripts.end());
        }
        std::string Z;
        Z += "//! 由宿主(WasmHost/ZigToolchain)扫描 script/src/ 后生成, 请勿手工修改。\n";
        Z += "//! 每个 .zig 脚本编译为独立的 wasm32-freestanding 可执行模块,\n";
        Z += "//! 安装到 <prefix>/bin/<name>.wasm(字节码缓存目录 script/wasm/)。\n";
        Z += "const std = @import(\"std\");\n\n";
        Z += "pub fn build(b: *std.Build) void {\n";
        Z += "    const target = b.resolveTargetQuery(.{\n";
        Z += "        .cpu_arch = .wasm32,\n";
        Z += "        .os_tag = .freestanding,\n";
        Z += "    });\n";
        Z += "    const optimize = b.standardOptimizeOption(.{\n";
        Z += "        .preferred_optimize_mode = .ReleaseSmall,\n";
        Z += "    });\n\n";
        Z += "    // 宿主反射生成的绑定, 以具名模块暴露(脚本内 @import(\"capella\"))\n";
        Z += "    const capella_mod = b.createModule(.{\n";
        Z += "        .root_source_file = b.path(\"binding/capella.zig\"),\n";
        Z += "        .target = target,\n";
        Z += "        .optimize = optimize,\n";
        Z += "    });\n\n";
        for (const std::string &Name : Scripts) {
            const std::string Stem = Name.substr(0, Name.size() - 4);
            Z += "    {\n";
            Z += "        const exe = b.addExecutable(.{\n";
            Z += "            .name = \"" + Stem + "\",\n";
            Z += "            .root_module = b.createModule(.{\n";
            Z += "                .root_source_file = b.path(\"src/" + Name + "\"),\n";
            Z += "                .target = target,\n";
            Z += "                .optimize = optimize,\n";
            Z += "                .imports = &.{.{ .name = \"capella\", .module = capella_mod }},\n";
            Z += "            }),\n";
            Z += "        });\n";
            Z += "        exe.export_memory = true; // 宿主按 wasm 线性内存读写字符串\n";
            Z += "        exe.stack_size = 256 * 1024; // 栈优先布局, 决定数据段偏移\n";
            Z += "        b.installArtifact(exe);\n";
            Z += "    }\n";
        }
        Z += "}\n";
        return Z;
    }

private:
    [[nodiscard]] static std::vector<std::string_view> splitView(std::string_view S, char Delim) {
        std::vector<std::string_view> Out;
        size_t Start = 0;
        while (Start <= S.size()) {
            const size_t Pos = S.find(Delim, Start);
            Out.push_back(S.substr(Start, Pos == std::string_view::npos ? S.size() - Start
                                                                        : Pos - Start));
            if (Pos == std::string_view::npos)
                break;
            Start = Pos + 1;
        }
        return Out;
    }
};

// ───────────────────────── WAMR 运行时 ─────────────────────────

class WasmRuntime {
public:
    explicit WasmRuntime(WasmHostABI &Abi) : Abi_(Abi) {
    }

    ~WasmRuntime() {
        teardownInstance();
        if (Initialized_)
            wasm_runtime_destroy();
    }

    WasmRuntime(const WasmRuntime &) = delete;
    WasmRuntime &operator=(const WasmRuntime &) = delete;

    [[nodiscard]] bool init(std::string &Error) {
        RuntimeInitArgs InitArgs{};
        InitArgs.mem_alloc_type = Alloc_With_System_Allocator;
        InitArgs.n_native_symbols =
            static_cast<uint32_t>(Abi_.nativeSymbols().size());
        InitArgs.native_module_name = "env";
        InitArgs.native_symbols = Abi_.nativeSymbols().data();
        if (!wasm_runtime_full_init(&InitArgs)) {
            Error = "wasm_runtime_full_init failed";
            return false;
        }
        Initialized_ = true;
        // C++ 异常(0xe06d7363)经宿主错误通道处理, 抑制 WAMR 向量异常处理器的
        // WARNING 级防御打印(异常仍会继续传播到宿主的 C++ catch)
        wasm_runtime_set_log_level(WASM_LOG_LEVEL_ERROR);
        return true;
    }

    /**
     * @brief 运行一个 .wasm: 加载 → 实例化 → 调 _start → 拆解
     * @param WasmPath 字节码路径
     * @param Error 失败原因(为空则成功)
     * @return 是否成功
     */
    [[nodiscard]] bool run(const fs::path &WasmPath, std::string &Error) {
        teardownInstance();

        std::ifstream In(WasmPath, std::ios::binary);
        if (!In) {
            Error = "cannot open " + WasmPath.string();
            return false;
        }
        const std::vector<uint8_t> Bytes(std::istreambuf_iterator<char>(In), {});
        if (Bytes.empty()) {
            Error = "empty wasm file";
            return false;
        }

        char ErrorBuf[256] = {};
        Module_ = wasm_runtime_load(
            const_cast<uint8_t *>(Bytes.data()), static_cast<uint32_t>(Bytes.size()),
            ErrorBuf, sizeof(ErrorBuf));
        if (!Module_) {
            Error = ErrorBuf;
            return false;
        }
        Inst_ = wasm_runtime_instantiate(Module_, StackSize_, 0, ErrorBuf, sizeof(ErrorBuf));
        if (!Inst_) {
            Error = ErrorBuf;
            wasm_runtime_unload(Module_);
            Module_ = nullptr;
            return false;
        }
        Env_ = wasm_runtime_create_exec_env(Inst_, StackSize_);
        if (!Env_) {
            Error = "create exec env failed";
            teardownInstance();
            return false;
        }

        wasm_function_inst_t Start = wasm_runtime_lookup_function(Inst_, "_start");
        if (!Start) {
            Error = "export _start not found (Zig 脚本需要 pub fn main)";
            teardownInstance();
            return false;
        }
        if (!wasm_runtime_call_wasm(Env_, Start, 0, nullptr)) {
            const char *Exc = wasm_runtime_get_exception(Inst_);
            Error = Exc ? Exc : "wasm trap";
            teardownInstance();
            return false;
        }
        teardownInstance();
        return true;
    }

private:
    void teardownInstance() {
        if (Env_) {
            wasm_runtime_destroy_exec_env(Env_);
            Env_ = nullptr;
        }
        if (Inst_) {
            wasm_runtime_deinstantiate(Inst_);
            Inst_ = nullptr;
        }
        if (Module_) {
            wasm_runtime_unload(Module_);
            Module_ = nullptr;
        }
    }

    WasmHostABI &Abi_;
    bool Initialized_ = false;
    static constexpr uint32_t StackSize_ = 64 * 1024;
    wasm_module_t Module_ = nullptr;
    wasm_module_inst_t Inst_ = nullptr;
    wasm_exec_env_t Env_ = nullptr;
};

} // namespace capella
