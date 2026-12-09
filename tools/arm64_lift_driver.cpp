// PE-aware batch lifting frontend for the x86 guest-state runtime.
#include <glog/logging.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/ModRef.h>
#include <llvm/Support/raw_ostream.h>
#include <remill/Arch/Arch.h>
#include <remill/BC/Optimizer.h>
#include <remill/BC/TraceLifter.h>
#include <remill/BC/Util.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

uint64_t ParseGuestAddress(const std::string &value) {
  size_t consumed = 0;
  const auto result = std::stoull(value, &consumed, 16);
  if (consumed != value.size() || result > UINT32_MAX) {
    throw std::runtime_error("Invalid x86 address " + value);
  }
  return result;
}

std::string Hex(uint64_t value) {
  std::ostringstream output;
  output << std::hex << std::setfill('0') << std::setw(8) << value;
  return output.str();
}

std::vector<std::string> Fields(std::string line) {
  if (!line.empty() && line.back() == '\r') line.pop_back();
  std::vector<std::string> result;
  std::istringstream input(line);
  std::string field;
  while (std::getline(input, field, '\t')) result.push_back(field);
  return result;
}

template <typename Callback>
void ReadTable(const std::string &path, Callback callback) {
  std::ifstream input(path);
  if (!input) throw std::runtime_error("Cannot open " + path);
  std::string line;
  while (std::getline(input, line)) {
    const auto fields = Fields(line);
    if (!fields.empty()) callback(fields);
  }
  if (!input.eof()) throw std::runtime_error("Cannot read " + path);
}

struct Options {
  std::string exe, ranges, entries, switches, bitcode, ir, metadata;
  std::set<uint64_t> selected;
};

Options ParseOptions(int argc, char **argv) {
  Options options;
  const std::map<std::string, std::string *> paths = {
      {"--exe", &options.exe}, {"--ranges", &options.ranges},
      {"--entries", &options.entries}, {"--switch-targets", &options.switches},
      {"--entries-file", &options.entries},
      {"--output", &options.bitcode}, {"--ir", &options.ir},
      {"--metadata", &options.metadata}};
  for (int index = 1; index < argc; ++index) {
    std::string key(argv[index]);
    if (key == "--help") {
      std::cout << "Usage: arm64-lift-driver --exe FILE --ranges TSV --output BC\n"
                   "  [--entry HEX]... [--entries-file FILE] [--switch-targets TSV]\n"
                   "  [--ir LL] [--metadata TSV]\n"
                   "Addresses are guest hexadecimal VAs. Without --entry or\n"
                   "--entries-file, all range catalog entries are selected.\n"
                   "The entries file accepts one VA per line or an entry TSV.\n";
      std::exit(0);
    }
    if (++index == argc) throw std::runtime_error("Missing value for " + key);
    if (key == "--entry") {
      options.selected.insert(ParseGuestAddress(argv[index]));
    } else if (auto found = paths.find(key); found != paths.end()) {
      *found->second = argv[index];
    } else {
      throw std::runtime_error("Unknown option " + key);
    }
  }
  if (options.exe.empty() || options.ranges.empty() || options.bitcode.empty()) {
    throw std::runtime_error("--exe, --ranges and --output are required");
  }
  if (options.metadata.empty()) options.metadata = options.bitcode + ".tsv";
  return options;
}

class PeImage {
 public:
  explicit PeImage(const std::string &path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("Cannot open PE " + path);
    const auto length = input.tellg();
    if (length < 64) throw std::runtime_error("Truncated PE");
    data.resize(static_cast<size_t>(length));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char *>(data.data()), data.size())) {
      throw std::runtime_error("Cannot read PE");
    }
    if (Read16(0) != 0x5a4d) throw std::runtime_error("Missing DOS signature");
    const size_t nt = Read32(0x3c);
    if (Read32(nt) != 0x4550 || Read16(nt + 4) != 0x14c ||
        Read16(nt + 24) != 0x10b) {
      throw std::runtime_error("Expected an x86 PE32 executable");
    }
    base = Read32(nt + 24 + 28);
    const size_t table = nt + 24 + Read16(nt + 20);
    for (size_t index = 0; index < Read16(nt + 6); ++index) {
      const size_t header = table + index * 40;
      if (!(Read32(header + 36) & 0x20000000)) continue;
      const uint64_t start = base + Read32(header + 12);
      const size_t raw_size = Read32(header + 16);
      const size_t offset = Read32(header + 20);
      const size_t mapped = std::min<size_t>(Read32(header + 8), raw_size);
      if (offset > data.size() || raw_size > data.size() - offset ||
          start + mapped > uint64_t(UINT32_MAX) + 1) {
        throw std::runtime_error("Invalid executable PE section");
      }
      sections.push_back({start, start + mapped, offset});
    }
    if (sections.empty()) throw std::runtime_error("PE has no executable bytes");
  }

  bool ReadByte(uint64_t address, uint8_t *byte) const {
    for (const auto &section : sections) {
      if (address >= section.start && address < section.end) {
        if (byte) *byte = data[section.offset + address - section.start];
        return true;
      }
    }
    return false;
  }

 private:
  struct Section { uint64_t start, end; size_t offset; };
  std::vector<uint8_t> data;
  std::vector<Section> sections;
  uint64_t base = 0;

  uint16_t Read16(size_t offset) const {
    if (offset > data.size() || data.size() - offset < 2) {
      throw std::runtime_error("Truncated PE field");
    }
    return uint16_t(data[offset]) | uint16_t(data[offset + 1]) << 8;
  }
  uint32_t Read32(size_t offset) const {
    return uint32_t(Read16(offset)) | uint32_t(Read16(offset + 2)) << 16;
  }
};

class PeTraceManager final : public remill::TraceManager {
 public:
  PeTraceManager(const remill::Arch *architecture, llvm::Module *semantics,
                 const PeImage &source, const std::set<uint64_t> &heads)
      : arch(architecture), module(semantics), image(source), trace_heads(heads) {}

  uint64_t active = UINT64_MAX;
  std::unordered_map<uint64_t, llvm::Function *> traces;
  std::set<uint64_t> external_targets;

  void SetLiftedTraceDefinition(uint64_t address, llvm::Function *function) override {
    traces[address] = function;
    external_targets.erase(address);
  }

  llvm::Function *GetLiftedTraceDefinition(uint64_t address) override {
    if (auto found = traces.find(address); found != traces.end()) return found->second;
    if (address == active) return nullptr;
    external_targets.insert(address);
    return Declaration(address);
  }

  llvm::Function *GetLiftedTraceDeclaration(uint64_t address) override {
    if (address == active || trace_heads.count(address)) return Declaration(address);
    return nullptr;
  }

  bool TryReadExecutableByte(uint64_t address, uint8_t *byte) override {
    return image.ReadByte(address, byte);
  }

 private:
  const remill::Arch *arch;
  llvm::Module *module;
  const PeImage &image;
  const std::set<uint64_t> &trace_heads;

  llvm::Function *Declaration(uint64_t address) {
    auto name = TraceName(address);
    if (auto function = module->getFunction(name)) return function;
    return arch->DeclareLiftedFunction(name, module);
  }
};

void PrepareSemantics(llvm::Module *module) {
  std::vector<llvm::GlobalVariable *> erase;
  for (auto &global : module->globals()) {
    if (global.getName() == "llvm.compiler.used" || global.getName().starts_with("ISEL_")) {
      erase.push_back(&global);
    }
  }
  for (auto global : erase) global->eraseFromParent();
  if (auto intrinsics = module->getFunction("__remill_intrinsics")) intrinsics->eraseFromParent();
  if (auto hypercall = module->getFunction("__remill_sync_hyper_call")) hypercall->deleteBody();
  for (auto &function : module->functions()) {
    if (!function.getName().starts_with("__remill_")) continue;
    function.setMemoryEffects(llvm::MemoryEffects::unknown());
    for (auto user : function.users()) {
      if (auto call = llvm::dyn_cast<llvm::CallBase>(user)) {
        call->setMemoryEffects(llvm::MemoryEffects::unknown());
      }
    }
  }
}

void WriteMetadata(const Options &options, const remill::Arch *arch,
                   PeTraceManager &manager, llvm::Module &output) {
  std::ofstream file(options.metadata);
  if (!file) throw std::runtime_error("Cannot write metadata " + options.metadata);
  file << "kind\taddress\tname\tdetail\n";
  for (const auto &[address, function] : std::map<uint64_t, llvm::Function *>(
           manager.traces.begin(), manager.traces.end())) {
    file << "trace\t" << Hex(address) << '\t' << function->getName().str()
         << '\t' << function->getInstructionCount() << '\n';
  }
  for (auto address : manager.external_targets) {
    file << "external\t" << Hex(address) << '\t' << manager.TraceName(address)
         << "\t__mgr_dispatch\n";
  }
  arch->ForEachRegister([&](const remill::Register *reg) {
    file << "register\t" << Hex(reg->offset) << '\t' << reg->name << '\t' << reg->size << '\n';
  });
  for (auto &function : output) {
    for (auto &block : function) {
      for (auto &instruction : block) {
        auto call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (!call || !call->getCalledFunction()) continue;
        auto name = call->getCalledFunction()->getName();
        if (name == "__remill_error" || name == "__remill_missing_block") {
          file << "unresolved\t\t" << function.getName().str() << '\t' << name.str() << '\n';
        }
      }
    }
  }
  if (!file) throw std::runtime_error("Cannot finish metadata");
}

}  // namespace

int main(int argc, char **argv) {
  google::InitGoogleLogging(argv[0]);
  try {
    auto options = ParseOptions(argc, argv);
    PeImage image(options.exe);
    std::set<uint64_t> heads;
    ReadTable(options.ranges, [&](const auto &fields) {
      if (fields[0] == "entry") return;
      if (fields.size() != 3) throw std::runtime_error("Expected entry/start/end_exclusive range TSV");
      const auto entry = ParseGuestAddress(fields[0]), start = ParseGuestAddress(fields[1]), end = ParseGuestAddress(fields[2]);
      if (start >= end || !image.ReadByte(entry, nullptr) ||
          !image.ReadByte(start, nullptr) || !image.ReadByte(end - 1, nullptr)) {
        throw std::runtime_error("Catalog range outside executable PE bytes");
      }
      heads.insert(entry);
    });
    if (!options.entries.empty()) {
      ReadTable(options.entries, [&](const auto &fields) {
        if (fields[0] != "entry") options.selected.insert(ParseGuestAddress(fields[0]));
      });
      if (options.selected.empty()) throw std::runtime_error("The entries file is empty");
    }
    if (options.selected.empty()) options.selected = heads;
    for (auto entry : options.selected) {
      if (!image.ReadByte(entry, nullptr)) {
        throw std::runtime_error("Selected entry outside executable memory " + Hex(entry));
      }
    }
    auto roots = options.selected;
    if (!options.switches.empty()) {
      ReadTable(options.switches, [&](const auto &fields) {
        if (fields[0] == "function_entry") return;
        if (fields.size() != 5) throw std::runtime_error("Expected verified_switch_targets TSV");
        if (!options.selected.count(ParseGuestAddress(fields[0]))) return;
        const auto target = ParseGuestAddress(fields[4]);
        if (!image.ReadByte(target, nullptr)) throw std::runtime_error("Switch target outside executable memory");
        roots.insert(target);
      });
    }
    heads.insert(roots.begin(), roots.end());
    llvm::LLVMContext context;
    auto arch = remill::Arch::Get(context, "windows", "x86");
    std::unique_ptr<llvm::Module> semantics(remill::LoadArchSemantics(arch.get()));
    if (!semantics) throw std::runtime_error("Cannot load Remill x86 semantics");
    PeTraceManager manager(arch.get(), semantics.get(), image, heads);
    remill::TraceLifter lifter(arch.get(), manager);
    for (auto entry : roots) {
      manager.active = entry;
      if (!lifter.Lift(entry)) throw std::runtime_error("Trace lifting failed at " + Hex(entry));
      std::cerr << "Lifted " << Hex(entry) << '\n';
    }
    PrepareSemantics(semantics.get());
    remill::OptimizationGuide guide{};
    guide.verify_input = guide.verify_output = true;
    remill::OptimizeModule(arch, semantics, manager.traces, guide);
    llvm::Module output("mgr_x86_guest_batch", context);
    arch->PrepareModuleDataLayout(&output);
    for (auto &[address, function] : manager.traces) remill::MoveFunctionIntoModule(function, &output);

    std::vector<llvm::Function *> external;
    for (auto &function : output) {
      if (function.isDeclaration() && function.getName().starts_with("sub_")) external.push_back(&function);
    }
    manager.external_targets.clear();
    for (auto function : external) {
      const auto address = ParseGuestAddress(function->getName().str().substr(4));
      manager.external_targets.insert(address);
      // Independently lifted batches may carry the same fallback. A strong
      // lifted definition from another batch takes precedence when linking.
      function->setLinkage(llvm::GlobalValue::WeakAnyLinkage);
      function->addFnAttr(llvm::Attribute::NoInline);
      auto dispatcher = output.getOrInsertFunction("__mgr_dispatch", function->getFunctionType());
      llvm::IRBuilder<> builder(llvm::BasicBlock::Create(context, "dispatch", function));
      std::vector<llvm::Value *> arguments;
      for (auto &argument : function->args()) arguments.push_back(&argument);
      builder.CreateRet(builder.CreateCall(dispatcher, arguments));
    }
    if (llvm::verifyModule(output, &llvm::errs())) throw std::runtime_error("Invalid lifted output module");
    if (!remill::StoreModuleToFile(&output, options.bitcode, true)) throw std::runtime_error("Cannot save bitcode");
    if (!options.ir.empty() && !remill::StoreModuleIRToFile(&output, options.ir, true)) {
      throw std::runtime_error("Cannot save LLVM IR");
    }
    WriteMetadata(options, arch.get(), manager, output);
    std::cout << "Defined " << manager.traces.size() << " traces, "
              << manager.external_targets.size() << " external dispatcher targets\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
