// main.cpp — the PY-AOT driver.
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include <llvm/Config/llvm-config.h>

#if LLVM_VERSION_MAJOR != 15
#error "PY-AOT is written against the LLVM 15 API"
#endif

#include <llvm/ADT/StringMap.h>
#include <llvm/ADT/Triple.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/SubtargetFeature.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Host.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>

#include "ast.h"

extern int yyparse();
extern FILE* yyin;
extern BlockStmt* root_node;

// Error reporting
namespace {
std::string g_source = "<stdin>";
int g_errors = 0;
}

void diag::setSourceName(const std::string& name) { g_source = name; }

void diag::error(int line, const std::string& message) {
    ++g_errors;
    std::fprintf(stderr, "%s:%d: error: %s\n", g_source.c_str(), line, message.c_str());
}

void diag::fatal(int line, const std::string& message) {
    error(line, message);
    std::exit(1);
}

int diag::errorCount() { return g_errors; }

namespace {

[[noreturn]] void driverError(const std::string& message) {
    std::fprintf(stderr, "pyaot: error: %s\n", message.c_str());
    std::exit(1);
}


// Command line
struct Options {
    std::string input;
    std::string output;         // default: the input name without extension (or .o with -c)
    bool compileOnly = false;   // -c
    bool emitLLVM = false;      // --emit-llvm: also write <out>.ll and <out>.opt.ll
    bool remarks = false;       // --remarks: report which loops were vectorized
    int optLevel = 3;
};

void printUsage() {
    std::printf(
        "usage: pyaot [options] <file.py>\n"
        "\n"
        "  -o <path>        output file (default: the input name without its extension)\n"
        "  -c               write an object file only\n"
        "  -O0 ... -O3      optimization level (default -O3)\n"
        "  --emit-llvm      also write <output>.ll (before optimization) and <output>.opt.ll\n"
        "  --remarks        report on stderr which loops were vectorized, and why others were not\n"
        "  --version        print the version\n");
}

Options parseArgs(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            printUsage();
            std::exit(0);
        } else if (a == "--version") {
            std::printf("PY-AOT 1.0 (LLVM %s, host %s, %s)\n", LLVM_VERSION_STRING,
                        llvm::sys::getDefaultTargetTriple().c_str(), llvm::sys::getHostCPUName().str().c_str());
            std::exit(0);
        } else if (a == "-o") {
            if (++i >= argc) driverError("missing file name after -o");
            opt.output = argv[i];
        } else if (a == "-c") {
            opt.compileOnly = true;
        } else if (a == "-O0" || a == "-O1" || a == "-O2" || a == "-O3") {
            opt.optLevel = a[2] - '0';
        } else if (a == "--emit-llvm") {
            opt.emitLLVM = true;
        } else if (a == "--remarks") {
            opt.remarks = true;
        } else if (a.size() > 1 && a[0] == '-') {
            driverError("unknown option '" + a + "' (see --help)");
        } else if (!opt.input.empty()) {
            driverError("more than one input file");
        } else {
            opt.input = a;
        }
    }
    if (opt.input.empty()) driverError("no input file (see --help)");
    if (opt.output.empty()) {
        std::string stem = llvm::sys::path::stem(opt.input).str();
        opt.output = opt.compileOnly ? stem + ".o" : stem;
    }
    return opt;
}

// Options for LLVM's own passes.
void configureLLVM(const Options& opt) {
    std::vector<const char*> args = {"pyaot"};
    args.push_back("-enable-load-in-loop-pre=false");
    if (opt.remarks) {
        args.push_back("-pass-remarks=loop-vectorize");
        args.push_back("-pass-remarks-missed=loop-vectorize");
        args.push_back("-pass-remarks-analysis=loop-vectorize");
    }
    llvm::cl::ParseCommandLineOptions(static_cast<int>(args.size()), args.data());
}


// Stages
std::unique_ptr<llvm::TargetMachine> createTargetMachine(int optLevel, llvm::Triple& triple) {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();

    triple = llvm::Triple(llvm::sys::getDefaultTargetTriple());
    std::string err;
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple.str(), err);
    if (!target) driverError("cannot find target '" + triple.str() + "': " + err);

    llvm::SubtargetFeatures features;
    llvm::StringMap<bool> hostFeatures;
    if (llvm::sys::getHostCPUFeatures(hostFeatures))
        for (const auto& f : hostFeatures) features.AddFeature(f.first(), f.second);

    llvm::CodeGenOpt::Level level = llvm::CodeGenOpt::Aggressive;
    if (optLevel == 0) level = llvm::CodeGenOpt::None;
    else if (optLevel == 1) level = llvm::CodeGenOpt::Less;
    else if (optLevel == 2) level = llvm::CodeGenOpt::Default;

    llvm::TargetOptions options;  // IEEE semantics, no contraction into FMA
    std::unique_ptr<llvm::TargetMachine> tm(target->createTargetMachine(
        triple.str(), llvm::sys::getHostCPUName(), features.getString(), options, llvm::Reloc::PIC_, {}, level));
    if (!tm) driverError("cannot create a target machine for '" + triple.str() + "'");
    return tm;
}

bool parse(const std::string& path) {
    FILE* in = std::fopen(path.c_str(), "r");
    if (!in) driverError("cannot open '" + path + "'");
    yyin = in;
    const int rc = yyparse();
    std::fclose(in);
    return rc == 0 && root_node != nullptr && diag::errorCount() == 0;
}

llvm::DISubprogram* createDebugInfo(llvm::Module& module, llvm::DIBuilder& dib, const Options& opt) {
    llvm::SmallString<256> abs(opt.input);
    llvm::sys::fs::make_absolute(abs);
    llvm::DIFile* file = dib.createFile(llvm::sys::path::filename(abs), llvm::sys::path::parent_path(abs));
    dib.createCompileUnit(llvm::dwarf::DW_LANG_Python, file, "PY-AOT", opt.optLevel > 0, "", 0, "",
                          llvm::DICompileUnit::LineTablesOnly);
    llvm::DISubroutineType* type = dib.createSubroutineType(dib.getOrCreateTypeArray({}));
    module.addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
    module.addModuleFlag(llvm::Module::Warning, "Dwarf Version", 4);
    return dib.createFunction(file, kEntryFunction, kEntryFunction, file, 1, type, 1, llvm::DINode::FlagZero,
                              llvm::DISubprogram::SPFlagDefinition);
}

bool writeIR(const llvm::Module& module, const std::string& path) {
    std::error_code ec;
    llvm::raw_fd_ostream os(path, ec, llvm::sys::fs::OF_Text);
    if (ec) {
        std::fprintf(stderr, "pyaot: error: cannot write '%s': %s\n", path.c_str(), ec.message().c_str());
        return false;
    }
    module.print(os, nullptr);
    return true;
}

void optimize(llvm::Module& module, llvm::TargetMachine& tm, int level) {
    // As in clang, vectorization, interleaving and unrolling start at -O2.
    llvm::PipelineTuningOptions tuning;
    tuning.LoopVectorization = level >= 2;
    tuning.SLPVectorization = level >= 2;
    tuning.LoopInterleaving = level >= 2;
    tuning.LoopUnrolling = level >= 2;

    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;
    llvm::PassBuilder pb(&tm, tuning);
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);

    const llvm::OptimizationLevel levels[] = {llvm::OptimizationLevel::O0, llvm::OptimizationLevel::O1,
                                              llvm::OptimizationLevel::O2, llvm::OptimizationLevel::O3};
    llvm::ModulePassManager mpm = level == 0 ? pb.buildO0DefaultPipeline(levels[0])
                                             : pb.buildPerModuleDefaultPipeline(levels[level]);
    mpm.run(module, mam);
}

bool emitObject(llvm::Module& module, llvm::TargetMachine& tm, const std::string& path) {
    std::error_code ec;
    llvm::raw_fd_ostream dest(path, ec, llvm::sys::fs::OF_None);
    if (ec) {
        std::fprintf(stderr, "pyaot: error: cannot write '%s': %s\n", path.c_str(), ec.message().c_str());
        return false;
    }
    llvm::legacy::PassManager pm;
    if (tm.addPassesToEmitFile(pm, dest, nullptr, llvm::CGFT_ObjectFile)) {
        std::fprintf(stderr, "pyaot: error: the target cannot emit object files\n");
        return false;
    }
    pm.run(module);
    return true;
}

// Links with the C compiler driver ($CC, or cc): cc runtime.o program.o -o out -lm.
// The runtime object is the one built next to the PY-AOT executable.
bool link(const char* argv0, const std::string& programObj, const std::string& output) {
    std::string exe = llvm::sys::fs::getMainExecutable(argv0, reinterpret_cast<void*>(&printUsage));
    llvm::SmallString<256> runtime(llvm::sys::path::parent_path(exe));
    llvm::sys::path::append(runtime, "runtime.o");
    if (!llvm::sys::fs::exists(runtime)) {
        std::fprintf(stderr, "pyaot: error: runtime object '%s' not found (run make)\n", runtime.c_str());
        return false;
    }

    const char* env = std::getenv("CC");
    const std::string ccName = (env && *env) ? env : "cc";
    llvm::ErrorOr<std::string> cc = llvm::sys::findProgramByName(ccName);
    if (!cc) {
        std::fprintf(stderr, "pyaot: error: C compiler '%s' not found\n", ccName.c_str());
        return false;
    }
    std::vector<llvm::StringRef> args = {*cc, runtime.str(), programObj, "-o", output, "-lm"};
    std::string errMsg;
    const int rc = llvm::sys::ExecuteAndWait(*cc, args, {}, {}, 0, 0, &errMsg);
    if (rc != 0) {
        std::fprintf(stderr, "pyaot: error: linking failed (%s exited with %d)%s%s\n", cc->c_str(), rc,
                     errMsg.empty() ? "" : ": ", errMsg.c_str());
        return false;
    }
    return true;
}

}

int main(int argc, char** argv) {
    Options opt = parseArgs(argc, argv);
    diag::setSourceName(opt.input);
    configureLLVM(opt);

    llvm::LLVMContext context;
    llvm::Module module(llvm::sys::path::stem(opt.input), context);
    module.setSourceFileName(opt.input);

    llvm::Triple triple;
    std::unique_ptr<llvm::TargetMachine> tm = createTargetMachine(opt.optLevel, triple);
    module.setTargetTriple(triple.str());
    module.setDataLayout(tm->createDataLayout());
    if (module.getDataLayout().getPointerSizeInBits() != 64) driverError("PY-AOT needs a 64-bit target");

    if (!parse(opt.input)) return 1;

    VarTable vars;
    if (!analyzeProgram(*root_node, vars)) return 1;

    std::unique_ptr<llvm::DIBuilder> dib;
    llvm::DISubprogram* scope = nullptr;
    if (opt.remarks) {
        dib = std::make_unique<llvm::DIBuilder>(module);
        scope = createDebugInfo(module, *dib, opt);
    }
    generateIR(*root_node, vars, module, scope);
    if (dib) dib->finalize();

    std::string msg;
    llvm::raw_string_ostream os(msg);
    if (llvm::verifyModule(module, &os)) {
        std::fprintf(stderr, "pyaot: internal error: invalid IR:\n%s\n", os.str().c_str());
        return 2;
    }

    // The IR files are named after the output, without its .o extension.
    std::string irBase = opt.output;
    if (opt.compileOnly && llvm::sys::path::extension(irBase) == ".o") irBase.resize(irBase.size() - 2);
    if (opt.emitLLVM && !writeIR(module, irBase + ".ll")) return 1;

    optimize(module, *tm, opt.optLevel);
    if (opt.emitLLVM && !writeIR(module, irBase + ".opt.ll")) return 1;

    if (opt.compileOnly) return emitObject(module, *tm, opt.output) ? 0 : 1;

    llvm::SmallString<128> obj;
    if (llvm::sys::fs::createTemporaryFile("pyaot", "o", obj)) driverError("cannot create a temporary file");
    const bool ok = emitObject(module, *tm, obj.str().str()) && link(argv[0], obj.str().str(), opt.output);
    llvm::sys::fs::remove(obj);
    return ok ? 0 : 1;
}
