#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <unistd.h>

#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/OptimizationLevel.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>

#include "codegen.h"
#include "error.h"
#include "lexer.h"
#include "parser.h"

#ifndef EIR_RUNTIME_LIB
#define EIR_RUNTIME_LIB "libeirrt.a"
#endif
#ifndef EIR_INSTALL_LIBDIR
#define EIR_INSTALL_LIBDIR "lib"
#endif
#ifndef EIR_CXX
#define EIR_CXX "c++"
#endif
#ifndef EIR_VERSION
#define EIR_VERSION "0.2.0"
#endif
#ifndef EIR_LLVM_VERSION
#define EIR_LLVM_VERSION "unknown"
#endif

using eir::EirError;

namespace {

[[noreturn]] void usage(int code) {
  llvm::errs()
      << "Eir compiler\n\n"
      << "Usage:\n"
      << "  eir build <file.eir> [more.eir ...] [-main module] [-o output]\n"
      << "  eir run <file.eir> [more.eir ...] [-main module] [-- program args...]\n"
      << "  eir emit-llvm <file.eir> [more.eir ...] [-main module] [-o output.ll]\n"
      << "  eir --version\n\n"
      << "Options:\n"
      << "  -o PATH            output path\n"
      << "  -main MODULE       module containing main/0 or main/1\n\n"
      << "Environment:\n"
      << "  EIR_SCHEDULERS=N   number of scheduler threads (default: CPU count)\n"
      << "  EIR_GC_TRACE=1     print per-process GC statistics to stderr\n";
  std::exit(code);
}

struct Options {
  std::string command;
  std::vector<std::string> inputs;
  std::string output;
  std::string entryModule;
  std::vector<std::string> programArgs;
  bool haveProgramArgs = false;
};

Options parseOptions(int argc, char** argv) {
  Options options;
  if (argc < 2) usage(1);
  options.command = argv[1];
  if (options.command == "--version" || options.command == "version") {
    llvm::outs() << "eir " << EIR_VERSION << " (LLVM " << EIR_LLVM_VERSION
                 << ")\n";
    std::exit(0);
  }
  if (options.command != "build" && options.command != "run" &&
      options.command != "emit-llvm") {
    usage(1);
  }

  int i = 2;
  for (; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--") {
      options.haveProgramArgs = true;
      ++i;
      break;
    }
    if (arg == "-o") {
      if (i + 1 >= argc) usage(1);
      options.output = argv[++i];
      continue;
    }
    if (arg == "-main" || arg == "--main") {
      if (i + 1 >= argc) usage(1);
      options.entryModule = argv[++i];
      continue;
    }
    if (arg == "-h" || arg == "--help") usage(0);
    options.inputs.push_back(arg);
  }
  if (options.haveProgramArgs) {
    for (; i < argc; ++i) options.programArgs.emplace_back(argv[i]);
  }
  if (options.inputs.empty()) usage(1);
  return options;
}

std::string defaultOutput(const std::string& input, const char* suffix) {
  size_t slash = input.find_last_of('/');
  std::string base = (slash == std::string::npos) ? input : input.substr(slash + 1);
  size_t dot = base.find_last_of('.');
  if (dot != std::string::npos) base = base.substr(0, dot);
  return base + suffix;
}

std::string executableDirectory() {
  char buffer[4096];
  ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
  if (length <= 0) return {};
  buffer[length] = '\0';
  std::string path(buffer);
  size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

std::string resolveRuntimeLibrary() {
  if (const char* env = std::getenv("EIR_RUNTIME_LIB")) {
    if (*env) return env;
  }

  std::vector<std::string> candidates;
  std::string dir = executableDirectory();
  if (!dir.empty()) {
    candidates.push_back(dir + "/libeirrt.a");
    candidates.push_back(dir + "/../" EIR_INSTALL_LIBDIR "/libeirrt.a");
    candidates.push_back(dir + "/../lib/libeirrt.a");
    candidates.push_back(dir + "/../lib64/libeirrt.a");
  }
  candidates.emplace_back(EIR_RUNTIME_LIB);

  for (const auto& candidate : candidates) {
    if (llvm::sys::fs::exists(candidate)) return candidate;
  }

  std::string message = "cannot locate libeirrt.a; set EIR_RUNTIME_LIB";
  for (const auto& candidate : candidates) message += "\n  tried: " + candidate;
  throw EirError(message, 0, 0);
}

std::string resolveCxx() {
  if (const char* env = std::getenv("EIR_CXX")) {
    if (*env) return env;
  }
  if (llvm::sys::fs::exists(EIR_CXX)) return EIR_CXX;

  for (const char* name : {"c++", "g++", "clang++"}) {
    auto found = llvm::sys::findProgramByName(name);
    if (found) return *found;
  }
  throw EirError("cannot locate a C++ compiler; set EIR_CXX", 0, 0);
}

std::unique_ptr<llvm::TargetMachine> createTargetMachine(
    llvm::Module& module) {
  std::string triple = llvm::sys::getDefaultTargetTriple();
  std::string error;
  const llvm::Target* target =
      llvm::TargetRegistry::lookupTarget(triple, error);
  if (!target) {
    throw EirError("cannot find LLVM target: " + error, 0, 0);
  }
  llvm::TargetOptions options;
  auto rm = std::optional<llvm::Reloc::Model>();
  std::string cpu = llvm::sys::getHostCPUName().str();
  if (cpu.empty()) cpu = "generic";
  std::unique_ptr<llvm::TargetMachine> machine(target->createTargetMachine(
      triple, cpu, "", options, rm));
  if (!machine) {
    throw EirError("cannot create target machine", 0, 0);
  }
  module.setTargetTriple(triple);
  module.setDataLayout(machine->createDataLayout());
  return machine;
}

void optimizeModule(llvm::Module& module, llvm::TargetMachine& machine) {
  llvm::LoopAnalysisManager loopAnalyses;
  llvm::FunctionAnalysisManager functionAnalyses;
  llvm::CGSCCAnalysisManager cgsccAnalyses;
  llvm::ModuleAnalysisManager moduleAnalyses;

  llvm::PassBuilder passBuilder(&machine);
  passBuilder.registerModuleAnalyses(moduleAnalyses);
  passBuilder.registerCGSCCAnalyses(cgsccAnalyses);
  passBuilder.registerFunctionAnalyses(functionAnalyses);
  passBuilder.registerLoopAnalyses(loopAnalyses);
  passBuilder.crossRegisterProxies(loopAnalyses, functionAnalyses,
                                   cgsccAnalyses, moduleAnalyses);

  llvm::ModulePassManager pipeline =
      passBuilder.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2);
  pipeline.run(module, moduleAnalyses);
}

void emitObject(llvm::Module& module, llvm::TargetMachine& machine,
                const std::string& path) {
  std::error_code ec;
  llvm::raw_fd_ostream output(path, ec, llvm::sys::fs::OF_None);
  if (ec) {
    throw EirError("cannot open object file '" + path + "': " + ec.message(),
                   0, 0);
  }
  llvm::legacy::PassManager passManager;
  if (machine.addPassesToEmitFile(passManager, output, nullptr,
                                  llvm::CodeGenFileType::ObjectFile)) {
    throw EirError("this target cannot emit object files", 0, 0);
  }
  passManager.run(module);
  output.close();
}

int linkExecutable(const std::string& objectPath, const std::string& outputPath,
                   const std::string& runtimeLibrary,
                   const std::string& cxx) {
  std::vector<llvm::StringRef> args;
  args.emplace_back(cxx);
  args.emplace_back(objectPath);
  args.emplace_back(runtimeLibrary);
  args.emplace_back("-o");
  args.emplace_back(outputPath);
  args.emplace_back("-pthread");
  args.emplace_back("-lm");
  args.emplace_back("-no-pie");
  args.emplace_back("-fno-use-linker-plugin");
  std::string error;
  int rc = llvm::sys::ExecuteAndWait(cxx, args, std::nullopt, {}, 0, 0,
                                     &error);
  if (rc != 0) {
    llvm::errs() << "eir: linker failed";
    if (!error.empty()) llvm::errs() << ": " << error;
    llvm::errs() << "\n";
  }
  return rc;
}

int runProgram(const std::string& binary,
               const std::vector<std::string>& programArgs) {
  std::vector<llvm::StringRef> args;
  args.reserve(programArgs.size() + 1);
  args.emplace_back(binary);
  for (const auto& arg : programArgs) args.emplace_back(arg);
  std::string error;
  int rc = llvm::sys::ExecuteAndWait(binary, args, std::nullopt, {}, 0, 0,
                                     &error);
  if (!error.empty()) {
    llvm::errs() << "eir: cannot run program: " << error << "\n";
  }
  return rc;
}

int compileAndRun(const Options& options) {
  eir::Program program;
  std::set<std::string> moduleNames;

  for (const auto& input : options.inputs) {
    auto buffer = llvm::MemoryBuffer::getFile(input);
    if (!buffer) {
      llvm::errs() << "eir: cannot read " << input << ": "
                   << buffer.getError().message() << "\n";
      return 1;
    }
    std::string source = (*buffer)->getBuffer().str();

    eir::Module module;
    try {
      eir::Lexer lexer(std::move(source));
      eir::Parser parser(lexer.tokenize());
      module = parser.parseModule();
    } catch (EirError& error) {
      if (error.file.empty()) error.file = input;
      throw;
    }
    if (!moduleNames.insert(module.name).second) {
      EirError error("module '" + module.name + "' is defined twice", 0, 0);
      error.file = input;
      throw error;
    }
    module.sourceFile = input;
    program.modules.push_back(std::move(module));
  }

  eir::CodeGenerator generator(program, options.entryModule);
  llvm::Module* module = generator.generate();

  std::string output = options.output;
  if (options.command == "emit-llvm") {
    if (output.empty()) output = defaultOutput(options.inputs.front(), ".ll");
    std::error_code ec;
    llvm::raw_fd_ostream os(output, ec, llvm::sys::fs::OF_None);
    if (ec) {
      llvm::errs() << "eir: cannot write " << output << ": " << ec.message()
                   << "\n";
      return 1;
    }
    module->print(os, nullptr);
    return 0;
  }

  auto machine = createTargetMachine(*module);
  optimizeModule(*module, *machine);

  std::string runtimeLibrary = resolveRuntimeLibrary();
  std::string cxx = resolveCxx();

  if (output.empty()) {
    output = (options.command == "run")
                 ? "/tmp/eir_run_" + std::to_string(::getpid()) + ".bin"
                 : defaultOutput(options.inputs.front(), "");
    if (output.empty()) output = "a.out";
  }

  std::string objectPath = output + ".eir.o";
  try {
    emitObject(*module, *machine, objectPath);
  } catch (...) {
    llvm::sys::fs::remove(objectPath);
    throw;
  }

  int rc = linkExecutable(objectPath, output, runtimeLibrary, cxx);
  llvm::sys::fs::remove(objectPath);
  if (rc != 0) {
    llvm::sys::fs::remove(output);
    return 1;
  }

  if (options.command == "build") {
    return 0;
  }

  rc = runProgram(output, options.programArgs);
  llvm::sys::fs::remove(output);
  return rc;
}

}  // namespace

int main(int argc, char** argv) {
  llvm::InitializeNativeTarget();
  llvm::InitializeNativeTargetAsmPrinter();
  llvm::InitializeNativeTargetAsmParser();

  Options options;
  try {
    options = parseOptions(argc, argv);
    return compileAndRun(options);
  } catch (const eir::EirError& error) {
    if (!error.line) {
      if (!error.file.empty()) {
        llvm::errs() << error.file << ": error: " << error.what() << "\n";
      } else {
        llvm::errs() << "eir: error: " << error.what() << "\n";
      }
    } else {
      std::string file = error.file;
      if (file.empty()) {
        file = options.inputs.empty() ? "<input>" : options.inputs.front();
      }
      llvm::errs() << file << ":" << error.line << ":"
                   << (error.column ? error.column : 1) << ": error: "
                   << error.what() << "\n";
    }
    return 1;
  } catch (const std::exception& error) {
    llvm::errs() << "eir: fatal: " << error.what() << "\n";
    return 1;
  }
}
