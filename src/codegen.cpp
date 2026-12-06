#include "codegen.h"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <llvm/IR/Attributes.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/raw_ostream.h>

#include "error.h"

namespace eir {
namespace {

// Value representation shared with runtime/runtime.cpp.
//
//   0b000  pointer to an 8-byte-aligned heap object
//   0b001  61-bit signed integer, value << 3 | 1
//   0b010  atom id, id << 3 | 2
//   0b011  pid, id << 3 | 3
//   0b100  special immediate (nil, unit, ...)
constexpr uint64_t kTagMask = 0x7;
constexpr uint64_t kTagPtr = 0;
constexpr uint64_t kTagInt = 1;
constexpr uint64_t kTagAtom = 2;
constexpr uint64_t kTagPid = 3;
constexpr uint64_t kTagSpecial = 4;

constexpr uint64_t kNil = (0ULL << 3) | kTagSpecial;

constexpr int64_t kMinSmallInt = -(1LL << 60);
constexpr int64_t kMaxSmallInt = (1LL << 60) - 1;

// Heap object type tags, mirrored in runtime.cpp.
enum ObjType : uint32_t {
  kObjTuple = 1,
  kObjCons = 2,
  kObjClosure = 3,
  kObjFloat = 4,
  kObjBinary = 5,
};

}  // namespace

struct CodeGenerator::Impl {
  using FuncKey = std::tuple<std::string, std::string, int>;

  struct FunctionInfo {
    const Module* module = nullptr;
    const Function* ast = nullptr;
    llvm::Function* llvm = nullptr;
  };
  struct Binding {
    std::string name;
    llvm::Value* addr = nullptr;
    bool initialized = true;
  };

  struct Scope {
    std::vector<Binding> vars;

    Binding* find(const std::string& name) {
      for (auto it = vars.rbegin(); it != vars.rend(); ++it) {
        if (it->name == name) return &*it;
      }
      return nullptr;
    }
    const Binding* find(const std::string& name) const {
      for (auto it = vars.rbegin(); it != vars.rend(); ++it) {
        if (it->name == name) return &*it;
      }
      return nullptr;
    }
    void add(const std::string& name, llvm::Value* addr, bool initialized = true) {
      vars.push_back({name, addr, initialized});
    }
  };

  struct RecvClausePlan {
    std::vector<std::pair<std::string, uint32_t>> newVars;
  };

  struct RecvPlan {
    std::vector<std::string> outerNames;
    std::vector<RecvClausePlan> clauses;
    uint32_t totalBinds = 0;
  };

  struct RootCtx {
    bool active = false;
    llvm::AllocaInst* token = nullptr;
    llvm::BasicBlock* prologue = nullptr;
    std::vector<llvm::Value*> slots;  // direct pointers to i64 slots
    struct RootArray {
      llvm::AllocaInst* alloca = nullptr;
      uint64_t count = 0;
    };
    std::vector<RootArray> arrays;
  };

  Impl(Program& p, std::string entry)
      : program(p), entryModuleName(std::move(entry)) {
    std::string moduleName = entryModuleName;
    if (moduleName.empty() && !program.modules.empty()) {
      moduleName = program.modules.front().name;
    }
    if (moduleName.empty()) moduleName = "eir";
    mod = std::make_unique<llvm::Module>(moduleName + ".eir", ctx);
  }

  // -------------------------------------------------------------------------
  // Setup
  // -------------------------------------------------------------------------

  void initTypes() {
    i1Ty = llvm::Type::getInt1Ty(ctx);
    i8Ty = llvm::Type::getInt8Ty(ctx);
    i32Ty = llvm::Type::getInt32Ty(ctx);
    i64Ty = llvm::Type::getInt64Ty(ctx);
    doubleTy = llvm::Type::getDoubleTy(ctx);
    ptrTy = llvm::PointerType::getUnqual(ctx);
  }

  uint64_t atomTag(uint32_t id) const {
    return (static_cast<uint64_t>(id) << 3) | kTagAtom;
  }

  uint64_t intTag(int64_t v) const {
    return (static_cast<uint64_t>(v) << 3) | kTagInt;
  }

  void collectAtomsFromPattern(const Pattern* p) {
    if (!p) return;
    if (p->kind == Pattern::Kind::Atom) addAtom(p->text);
    for (const auto& e : p->elems) collectAtomsFromPattern(e.get());
    collectAtomsFromPattern(p->tail.get());
  }

  void collectAtomsFromExpr(const Expr* e) {
    if (!e) return;
    switch (e->kind) {
      case Expr::Kind::Atom:
        addAtom(e->text);
        break;
      case Expr::Kind::Match:
        collectAtomsFromPattern(e->pattern.get());
        collectAtomsFromExpr(e->rhs.get());
        break;
      default:
        break;
    }
    collectAtomsFromExpr(e->lhs.get());
    collectAtomsFromExpr(e->rhs.get());
    if (e->callee && e->callee->kind != Expr::Kind::Atom) {
      collectAtomsFromExpr(e->callee.get());
    }
    collectAtomsFromExpr(e->listTail.get());
    collectAtomsFromExpr(e->subject.get());
    for (const auto& elem : e->elems) collectAtomsFromExpr(elem.get());
    for (const auto& expr : e->body) collectAtomsFromExpr(expr.get());
    for (const auto& clause : e->clauses) {
      collectAtomsFromPattern(clause.pattern.get());
      collectAtomsFromExpr(clause.guard.get());
      for (const auto& expr : clause.body) collectAtomsFromExpr(expr.get());
    }
  }

  void addAtom(const std::string& name) {
    if (atomIds.count(name)) return;
    uint32_t id = static_cast<uint32_t>(atoms.size());
    atomIds.emplace(name, id);
    atoms.push_back(name);
  }

  void collectAtoms() {
    // Must stay in sync with runtime.cpp's builtin atom ids.
    addAtom("true");
    addAtom("false");
    addAtom("ok");
    addAtom("error");
    addAtom("undefined");
    addAtom("EXIT");
    addAtom("normal");
    addAtom("noproc");
    addAtom("trap_exit");
    addAtom("kill");

    for (const auto& module : program.modules) {
      for (const auto& fn : module.functions) {
        for (const auto& clause : fn.clauses) {
          for (const auto& p : clause.patterns) collectAtomsFromPattern(p.get());
          collectAtomsFromExpr(clause.guard.get());
          for (const auto& e : clause.body) collectAtomsFromExpr(e.get());
        }
      }
    }
  }

  llvm::Constant* atomValue(uint32_t id) {
    return llvm::ConstantInt::get(i64Ty, atomTag(id));
  }

  llvm::Constant* atomValue(const std::string& name) {
    auto it = atomIds.find(name);
    if (it == atomIds.end()) {
      throw EirError("internal error: uninterned atom '" + name + "'", 0, 0);
    }
    return atomValue(it->second);
  }

  llvm::Constant* nilValue() {
    return llvm::ConstantInt::get(i64Ty, kNil);
  }

  llvm::Constant* trueValue() { return atomValue("true"); }
  llvm::Constant* falseValue() { return atomValue("false"); }

  llvm::Constant* smallInt(int64_t v, int line) {
    if (v < kMinSmallInt || v > kMaxSmallInt) {
      throw EirError("integer literal out of 61-bit range", line, 1);
    }
    return llvm::ConstantInt::get(i64Ty, intTag(v));
  }

  llvm::FunctionCallee declare(llvm::StringRef name, llvm::Type* ret,
                               llvm::ArrayRef<llvm::Type*> params,
                               bool noreturn = false) {
    auto fc = mod->getOrInsertFunction(
        name, llvm::FunctionType::get(ret, params, false));
    if (noreturn) {
      if (auto* fn = llvm::dyn_cast<llvm::Function>(fc.getCallee())) {
        fn->addFnAttr(llvm::Attribute::NoReturn);
      }
    }
    return fc;
  }

  void declareRuntime() {
    fTick = declare("eir_tick", llvm::Type::getVoidTy(ctx), {});
    fGcPoint = declare("eir_gc_point", llvm::Type::getVoidTy(ctx), {});
    fGcForce = declare("eir_gc_force", llvm::Type::getVoidTy(ctx), {});
    fRootsEnter = declare("eir_roots_enter", i64Ty, {ptrTy, i64Ty});
    fRootsLeave = declare("eir_roots_leave", llvm::Type::getVoidTy(ctx), {i64Ty});
    fRegisterExport = declare("eir_register_export", i32Ty,
                              {ptrTy, ptrTy, i32Ty, ptrTy});
    fBoot = declare("eir_boot", i32Ty,
                    {i32Ty, ptrTy, ptrTy, i64Ty, ptrTy});
    fSelf = declare("eir_self", i64Ty, {});
    fArgs = declare("eir_args", i64Ty, {});
    fSend = declare("eir_send", i64Ty, {i64Ty, i64Ty});
    fSpawn = declare("eir_spawn", i64Ty, {i64Ty});
    fSpawnLink = declare("eir_spawn_link", i64Ty, {i64Ty});
    fLink = declare("eir_link", i64Ty, {i64Ty});
    fUnlink = declare("eir_unlink", i64Ty, {i64Ty});
    fProcessFlag = declare("eir_process_flag", i64Ty, {i64Ty, i64Ty});
    fApply = declare("eir_apply", i64Ty, {i64Ty, ptrTy, i32Ty});

    // (predicate, binds, n_binds, outer, n_outer, clause_out)
    fReceive = declare("eir_receive", i64Ty,
                       {ptrTy, ptrTy, i32Ty, ptrTy, i32Ty, ptrTy});

    fTupleAlloc = declare("eir_tuple_alloc", i64Ty, {i32Ty});
    fCons = declare("eir_cons", i64Ty, {i64Ty, i64Ty});
    fFloatNew = declare("eir_float_new", i64Ty, {doubleTy});
    fStringNew = declare("eir_string_new", i64Ty, {ptrTy, i64Ty});
    fClosureNew = declare("eir_closure_new", i64Ty, {ptrTy, i32Ty, i64Ty});

    fAdd = declare("eir_add", i64Ty, {i64Ty, i64Ty});
    fSub = declare("eir_sub", i64Ty, {i64Ty, i64Ty});
    fMul = declare("eir_mul", i64Ty, {i64Ty, i64Ty});
    fDiv = declare("eir_div", i64Ty, {i64Ty, i64Ty});
    fIntDiv = declare("eir_idiv", i64Ty, {i64Ty, i64Ty});
    fRem = declare("eir_rem", i64Ty, {i64Ty, i64Ty});
    fNeg = declare("eir_neg", i64Ty, {i64Ty});

    fEqual = declare("eir_equal", i64Ty, {i64Ty, i64Ty});
    fExactEqual = declare("eir_exact_equal", i64Ty, {i64Ty, i64Ty});
    fNotEqual = declare("eir_not_equal", i64Ty, {i64Ty, i64Ty});
    fLt = declare("eir_lt", i64Ty, {i64Ty, i64Ty});
    fLe = declare("eir_le", i64Ty, {i64Ty, i64Ty});
    fGt = declare("eir_gt", i64Ty, {i64Ty, i64Ty});
    fGe = declare("eir_ge", i64Ty, {i64Ty, i64Ty});
    fNot = declare("eir_not", i64Ty, {i64Ty});
    fMatchFloat = declare("eir_match_float", i1Ty, {i64Ty, doubleTy});

    fPrint = declare("eir_print", i64Ty, {i64Ty});
    fPrintln = declare("eir_println", i64Ty, {i64Ty});
    fLength = declare("eir_length", i64Ty, {i64Ty});
    fTupleSize = declare("eir_tuple_size", i64Ty, {i64Ty});

    fIsInteger = declare("eir_is_integer", i64Ty, {i64Ty});
    fIsAtom = declare("eir_is_atom", i64Ty, {i64Ty});
    fIsPid = declare("eir_is_pid", i64Ty, {i64Ty});
    fIsFloat = declare("eir_is_float", i64Ty, {i64Ty});
    fIsTuple = declare("eir_is_tuple", i64Ty, {i64Ty});
    fIsList = declare("eir_is_list", i64Ty, {i64Ty});

    fFunctionClause = declare("eir_function_clause", i64Ty, {ptrTy, ptrTy, i32Ty},
                              true);
    fCaseClause = declare("eir_case_clause", i64Ty, {}, true);
    fBadMatch = declare("eir_badmatch", i64Ty, {ptrTy}, true);
    fBadArg = declare("eir_badarg", i64Ty, {ptrTy}, true);
    fExit = declare("eir_exit", i64Ty, {i64Ty}, true);
  }

  static std::string mangle(const std::string& name) {
    std::string out;
    out.reserve(name.size() * 3);
    for (unsigned char c : name) {
      if (std::isalnum(c)) {
        out.push_back(static_cast<char>(c));
      } else {
        char buffer[4];
        std::snprintf(buffer, sizeof(buffer), "_%02x", c);
        out += buffer;
      }
    }
    return std::to_string(name.size()) + "_" + out;
  }

  static std::string fnSymbol(const std::string& module,
                              const std::string& name, int arity) {
    return "eir_" + mangle(module) + "_" + mangle(name) + "_" +
           std::to_string(arity);
  }

  static std::string slotSymbol(const std::string& module,
                                const std::string& name, int arity) {
    return "eir_slot_" + mangle(module) + "_" + mangle(name) + "_" +
           std::to_string(arity);
  }

  void declareUserFunctions() {
    std::set<std::string> moduleNames;
    for (const auto& module : program.modules) {
      if (!moduleNames.insert(module.name).second) {
        throw EirError("module '" + module.name + "' is defined twice", 0, 0);
      }
      for (const auto& fn : module.functions) {
        FuncKey key{module.name, fn.name, fn.arity};
        if (functionsByKey.count(key)) {
          EirError error("function " + fn.name + "/" +
                             std::to_string(fn.arity) + " is defined twice",
                         fn.line, 1);
          error.file = module.sourceFile;
          throw error;
        }
        std::vector<llvm::Type*> params(fn.arity, i64Ty);
        auto* fnType = llvm::FunctionType::get(i64Ty, params, false);
        auto* lf = llvm::Function::Create(
            fnType, llvm::GlobalValue::ExternalLinkage,
            fnSymbol(module.name, fn.name, fn.arity), mod.get());
        lf->setCallingConv(llvm::CallingConv::C);
        functionsByKey[key] = FunctionInfo{&module, &fn, lf};
      }
    }

    // Exported functions get a stable writable slot. Remote calls load the
    // slot, so a hot loader can replace the implementation atomically.
    for (const auto& module : program.modules) {
      for (const auto& exp : module.exports) {
        FuncKey key{module.name, exp.first, exp.second};
        auto it = functionsByKey.find(key);
        if (it == functionsByKey.end()) {
          EirError error("exported function " + exp.first + "/" +
                             std::to_string(exp.second) + " is not defined",
                         module.functions.empty() ? 0 : module.functions.front().line,
                         1);
          error.file = module.sourceFile;
          throw error;
        }
        if (exportSlots.count(key)) continue;
        auto* slot = new llvm::GlobalVariable(
            *mod, ptrTy, false, llvm::GlobalValue::ExternalLinkage,
            it->second.llvm, slotSymbol(module.name, exp.first, exp.second));
        exportSlots[key] = slot;
      }
    }
  }

  // -------------------------------------------------------------------------
  // Small IR helpers
  // -------------------------------------------------------------------------

  llvm::AllocaInst* createEntryAlloca(llvm::Type* type, const std::string& name) {
    llvm::BasicBlock& entry = currentFn->getEntryBlock();
    llvm::IRBuilder<> tmp(&entry, entry.begin());
    return tmp.CreateAlloca(type, nullptr, name);
  }

  llvm::AllocaInst* createSlot(const std::string& name) {
    llvm::AllocaInst* slot = createEntryAlloca(i64Ty, name);
    registerRootSlot(slot);
    return slot;
  }

  void registerRootSlot(llvm::Value* slot) {
    if (roots_.active) roots_.slots.push_back(slot);
  }

  void registerRootArray(llvm::AllocaInst* array, size_t count) {
    if (!roots_.active) return;
    roots_.arrays.push_back({array, count});
  }

  llvm::Value* rootValue(llvm::Value* value) {
    if (!roots_.active || llvm::isa<llvm::Constant>(value)) return value;
    llvm::AllocaInst* slot = createSlot("expr");
    ir.CreateStore(value, slot);
    return ir.CreateLoad(i64Ty, slot);
  }

  void finishRootSetup(llvm::BasicBlock* prologue,
                       const std::function<void()>& stores, bool gcPoint,
                       bool tick, llvm::BasicBlock* next) {
    ir.SetInsertPoint(prologue);
    std::vector<llvm::Value*> allSlots = roots_.slots;
    for (const RootCtx::RootArray& array : roots_.arrays) {
      auto* arrayTy =
          llvm::dyn_cast<llvm::ArrayType>(array.alloca->getAllocatedType());
      if (!arrayTy) {
        throw EirError("internal: root array is not an array", 0, 0);
      }
      llvm::Value* base = ir.CreateInBoundsGEP(
          arrayTy, array.alloca,
          {llvm::ConstantInt::get(i32Ty, 0),
           llvm::ConstantInt::get(i32Ty, 0)});
      for (uint64_t i = 0; i < array.count; ++i) {
        allSlots.push_back(
            ir.CreateGEP(i64Ty, base, llvm::ConstantInt::get(i64Ty, i)));
      }
    }

    size_t count = allSlots.size();
    auto* descTy = llvm::ArrayType::get(ptrTy, count);
    llvm::AllocaInst* desc = createEntryAlloca(descTy, "roots.desc");

    ir.SetInsertPoint(prologue);

    // Every root slot starts as nil. This matters because the prologue GC can
    // run before pattern matching has initialized anything.
    for (llvm::Value* slot : allSlots) {
      ir.CreateStore(nilValue(), slot);
    }
    stores();

    llvm::Value* descBase = ir.CreateInBoundsGEP(
        descTy, desc,
        {llvm::ConstantInt::get(i32Ty, 0), llvm::ConstantInt::get(i32Ty, 0)});
    for (size_t i = 0; i < count; ++i) {
      ir.CreateStore(
          allSlots[i],
          ir.CreateGEP(ptrTy, descBase,
                       llvm::ConstantInt::get(i32Ty, i)));
    }
    llvm::Value* token = ir.CreateCall(
        fRootsEnter, {descBase, llvm::ConstantInt::get(i64Ty, count)});
    ir.CreateStore(token, roots_.token);
    if (gcPoint) ir.CreateCall(fGcPoint, {});
    if (tick) ir.CreateCall(fTick, {});
    ir.CreateBr(next);
  }

  void emitReturn(llvm::Value* value) {
    if (roots_.active) {
      llvm::Value* token = ir.CreateLoad(i64Ty, roots_.token);
      ir.CreateCall(fRootsLeave, {token});
    }
    ir.CreateRet(value);
  }

  void emitPredicateReturn(llvm::Value* value) {
    if (roots_.active) {
      llvm::Value* token = ir.CreateLoad(i64Ty, roots_.token);
      ir.CreateCall(fRootsLeave, {token});
    }
    ir.CreateRet(value);
  }

  llvm::Value* load(const Binding* binding) {
    return ir.CreateLoad(i64Ty, binding->addr);
  }

  llvm::Value* loadAddr(llvm::Value* addr) {
    return ir.CreateLoad(i64Ty, addr);
  }

  llvm::Value* isTag(llvm::Value* v, uint64_t tag) {
    llvm::Value* masked =
        ir.CreateAnd(v, llvm::ConstantInt::get(i64Ty, kTagMask));
    return ir.CreateICmpEQ(masked, llvm::ConstantInt::get(i64Ty, tag));
  }

  llvm::Value* isTrue(llvm::Value* v) {
    return ir.CreateICmpEQ(v, trueValue());
  }

  void require(llvm::Value* condition, llvm::BasicBlock* fail) {
    auto* ok = llvm::BasicBlock::Create(ctx, "ok", currentFn);
    ir.CreateCondBr(condition, ok, fail);
    ir.SetInsertPoint(ok);
  }

  void branchIfEqual(llvm::Value* a, llvm::Value* b, llvm::BasicBlock* fail) {
    llvm::Value* eq = ir.CreateCall(fExactEqual, {a, b});
    require(isTrue(eq), fail);
  }

  llvm::Value* objectPtr(llvm::Value* v) {
    return ir.CreateIntToPtr(v, ptrTy);
  }

  llvm::Value* fieldPtr(llvm::Value* obj, uint64_t offset) {
    return ir.CreateGEP(i8Ty, obj, llvm::ConstantInt::get(i64Ty, offset));
  }

  llvm::Value* loadField(llvm::Value* obj, uint64_t offset) {
    return ir.CreateLoad(i64Ty, fieldPtr(obj, offset));
  }

  llvm::Value* requireObject(llvm::Value* v, uint32_t objType, bool checkArity,
                             uint32_t arity, llvm::BasicBlock* fail) {
    require(isTag(v, kTagPtr), fail);
    llvm::Value* obj = objectPtr(v);
    llvm::Value* type = ir.CreateLoad(i32Ty, obj);
    require(ir.CreateICmpEQ(type, llvm::ConstantInt::get(i32Ty, objType)), fail);
    if (checkArity) {
      llvm::Value* actual =
          ir.CreateLoad(i32Ty, fieldPtr(obj, 4));
      require(ir.CreateICmpEQ(actual, llvm::ConstantInt::get(i32Ty, arity)),
              fail);
    }
    return obj;
  }

  llvm::Value* tupleFromValues(const std::vector<llvm::Value*>& values) {
    llvm::Value* obj = ir.CreateCall(
        fTupleAlloc, {llvm::ConstantInt::get(i32Ty, values.size())});
    llvm::Value* base = objectPtr(obj);
    for (size_t i = 0; i < values.size(); ++i) {
      ir.CreateStore(values[i], fieldPtr(base, 8 + i * 8));
    }
    return obj;
  }

  llvm::Constant* stringConstant(const std::string& s, bool nullTerminate) {
    auto& cache = nullTerminate ? cStringGlobals : rawStringGlobals;
    auto it = cache.find(s);
    if (it != cache.end()) return it->second;

    llvm::Constant* init = llvm::ConstantDataArray::getString(ctx, s, nullTerminate);
    auto* gv = new llvm::GlobalVariable(
        *mod, init->getType(), true, llvm::GlobalValue::PrivateLinkage, init,
        ".eir.str");
    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    llvm::Constant* zero = llvm::ConstantInt::get(i32Ty, 0);
    llvm::Constant* indices[2] = {zero, zero};
    llvm::Constant* ptr = llvm::ConstantExpr::getInBoundsGetElementPtr(
        init->getType(), gv, indices);
    cache[s] = ptr;
    return ptr;
  }

  static std::string objTypeName(uint32_t) { return ""; }

  // -------------------------------------------------------------------------
  // Pattern compilation
  // -------------------------------------------------------------------------

  void emitPattern(const Pattern& pattern, llvm::Value* value, Scope& scope,
                   llvm::BasicBlock* fail) {
    switch (pattern.kind) {
      case Pattern::Kind::Wildcard:
        return;

      case Pattern::Kind::Var: {
        Binding* binding = scope.find(pattern.text);
        if (!binding) {
          llvm::AllocaInst* slot = createSlot(pattern.text);
          ir.CreateStore(value, slot);
          scope.add(pattern.text, slot, true);
        } else if (!binding->initialized) {
          ir.CreateStore(value, binding->addr);
          binding->initialized = true;
        } else {
          branchIfEqual(load(binding), value, fail);
        }
        return;
      }

      case Pattern::Kind::Int: {
        require(ir.CreateICmpEQ(value, smallInt(pattern.intValue, pattern.line)),
                fail);
        return;
      }

      case Pattern::Kind::Float: {
        llvm::Value* ok = ir.CreateCall(
            fMatchFloat, {value, llvm::ConstantFP::get(doubleTy, pattern.floatValue)});
        require(ok, fail);
        return;
      }

      case Pattern::Kind::Atom: {
        require(isTag(value, kTagAtom), fail);
        require(ir.CreateICmpEQ(value, atomValue(pattern.text)), fail);
        return;
      }

      case Pattern::Kind::Tuple: {
        llvm::Value* obj = requireObject(value, kObjTuple, true,
                                         static_cast<uint32_t>(pattern.elems.size()),
                                         fail);
        for (size_t i = 0; i < pattern.elems.size(); ++i) {
          emitPattern(*pattern.elems[i], loadField(obj, 8 + i * 8), scope, fail);
        }
        return;
      }

      case Pattern::Kind::List: {
        llvm::Value* current = value;
        for (const auto& elem : pattern.elems) {
          llvm::Value* obj = requireObject(current, kObjCons, false, 0, fail);
          llvm::Value* head = loadField(obj, 8);
          llvm::Value* tail = loadField(obj, 16);
          emitPattern(*elem, head, scope, fail);
          current = tail;
        }
        if (pattern.tail) {
          emitPattern(*pattern.tail, current, scope, fail);
        } else {
          require(ir.CreateICmpEQ(current, nilValue()), fail);
        }
        return;
      }
    }
  }

  // -------------------------------------------------------------------------
  // Expressions
  // -------------------------------------------------------------------------

  llvm::Value* compileBodyValue(const std::vector<ExprPtr>& body, Scope& scope) {
    llvm::Value* value = nullptr;
    for (const auto& expr : body) value = compileExpr(*expr, scope);
    return value;
  }

  void compileBodyReturning(const std::vector<ExprPtr>& body, Scope& scope) {
    if (body.empty()) {
      throw EirError("empty body", 0, 0);
    }
    for (size_t i = 0; i + 1 < body.size(); ++i) {
      compileExpr(*body[i], scope);
    }
    compileReturning(*body.back(), scope);
  }

  llvm::Value* compileExpr(const Expr& expr, Scope& scope) {
    return rootValue(compileExprRaw(expr, scope));
  }

  llvm::Value* compileExprRaw(const Expr& expr, Scope& scope) {
    switch (expr.kind) {
      case Expr::Kind::Int:
        return smallInt(expr.intValue, expr.line);

      case Expr::Kind::Float:
        return ir.CreateCall(
            fFloatNew,
            {llvm::ConstantFP::get(doubleTy, expr.floatValue)});

      case Expr::Kind::Atom:
        return atomValue(expr.text);

      case Expr::Kind::String:
        return ir.CreateCall(
            fStringNew,
            {stringConstant(expr.text, false),
             llvm::ConstantInt::get(i64Ty, expr.text.size())});

      case Expr::Kind::Var: {
        Binding* binding = scope.find(expr.text);
        if (!binding || !binding->initialized) {
          throw EirError("unbound variable '" + expr.text + "'", expr.line, 1);
        }
        return load(binding);
      }

      case Expr::Kind::Tuple: {
        std::vector<llvm::Value*> values;
        values.reserve(expr.elems.size());
        for (const auto& elem : expr.elems) {
          values.push_back(compileExpr(*elem, scope));
        }
        return tupleFromValues(values);
      }

      case Expr::Kind::List: {
        std::vector<llvm::Value*> values;
        values.reserve(expr.elems.size());
        for (const auto& elem : expr.elems) {
          values.push_back(compileExpr(*elem, scope));
        }
        llvm::Value* list =
            expr.listTail ? compileExpr(*expr.listTail, scope) : nilValue();
        for (auto it = values.rbegin(); it != values.rend(); ++it) {
          list = ir.CreateCall(fCons, {*it, list});
        }
        return list;
      }

      case Expr::Kind::Call:
        return compileCall(expr, scope, false);

      case Expr::Kind::Fun:
        return compileFun(expr, scope);

      case Expr::Kind::FunRef:
        return compileFunRef(expr, scope);

      case Expr::Kind::Case:
        return compileCase(expr, scope, false);

      case Expr::Kind::Receive:
        return compileReceive(expr, scope, false);

      case Expr::Kind::Match: {
        llvm::Value* value = compileExpr(*expr.rhs, scope);
        auto* ok = llvm::BasicBlock::Create(ctx, "match.ok", currentFn);
        auto* fail = llvm::BasicBlock::Create(ctx, "match.fail", currentFn);
        emitPattern(*expr.pattern, value, scope, fail);
        ir.CreateBr(ok);
        ir.SetInsertPoint(fail);
        ir.CreateCall(fBadMatch, {stringConstant("match", true)});
        ir.CreateUnreachable();
        ir.SetInsertPoint(ok);
        return value;
      }

      case Expr::Kind::Unary: {
        llvm::Value* operand = compileExpr(*expr.lhs, scope);
        if (expr.text == "-") return ir.CreateCall(fNeg, {operand});
        if (expr.text == "not") return ir.CreateCall(fNot, {operand});
        break;
      }

      case Expr::Kind::Binary: {
        if (expr.text == "andalso" || expr.text == "orelse") {
          return compileShortCircuit(expr, scope);
        }
        if (expr.text == "+") {
          return compileCheckedArithmetic(expr, scope, fAdd,
                                          llvm::Intrinsic::sadd_with_overflow);
        }
        if (expr.text == "-") {
          return compileCheckedArithmetic(expr, scope, fSub,
                                          llvm::Intrinsic::ssub_with_overflow);
        }
        if (expr.text == "*") {
          return compileCheckedArithmetic(expr, scope, fMul,
                                          llvm::Intrinsic::smul_with_overflow);
        }
        llvm::Value* lhs = compileExpr(*expr.lhs, scope);
        llvm::Value* rhs = compileExpr(*expr.rhs, scope);
        if (expr.text == "/") return ir.CreateCall(fDiv, {lhs, rhs});
        if (expr.text == "div") return ir.CreateCall(fIntDiv, {lhs, rhs});
        if (expr.text == "rem") return ir.CreateCall(fRem, {lhs, rhs});
        if (expr.text == "==") return ir.CreateCall(fEqual, {lhs, rhs});
        if (expr.text == "/=") return ir.CreateCall(fNotEqual, {lhs, rhs});
        if (expr.text == "<") return ir.CreateCall(fLt, {lhs, rhs});
        if (expr.text == "=<") return ir.CreateCall(fLe, {lhs, rhs});
        if (expr.text == ">") return ir.CreateCall(fGt, {lhs, rhs});
        if (expr.text == ">=") return ir.CreateCall(fGe, {lhs, rhs});
        if (expr.text == "!") return ir.CreateCall(fSend, {lhs, rhs});
        break;
      }

      case Expr::Kind::Block:
        return compileBodyValue(expr.elems, scope);
    }
    throw EirError("cannot compile expression", expr.line, 1);
  }

  llvm::Value* compileCheckedArithmetic(const Expr& expr, Scope& scope,
                                        llvm::FunctionCallee slow,
                                        llvm::Intrinsic::ID intrinsicId) {
    llvm::Value* a = compileExpr(*expr.lhs, scope);
    llvm::Value* b = compileExpr(*expr.rhs, scope);

    auto* fast = llvm::BasicBlock::Create(ctx, "arith.fast", currentFn);
    auto* slowBlock = llvm::BasicBlock::Create(ctx, "arith.slow", currentFn);
    auto* taggedBlock = llvm::BasicBlock::Create(ctx, "arith.tagged", currentFn);
    auto* merge = llvm::BasicBlock::Create(ctx, "arith.merge", currentFn);

    llvm::Value* bothInts =
        ir.CreateAnd(isTag(a, kTagInt), isTag(b, kTagInt));
    ir.CreateCondBr(bothInts, fast, slowBlock);

    ir.SetInsertPoint(fast);
    llvm::Value* ai =
        ir.CreateAShr(a, llvm::ConstantInt::get(i64Ty, 3));
    llvm::Value* bi =
        ir.CreateAShr(b, llvm::ConstantInt::get(i64Ty, 3));
    llvm::Function* intrinsic = llvm::Intrinsic::getDeclaration(
        mod.get(), intrinsicId, {i64Ty});
    llvm::CallInst* rawCall = ir.CreateCall(intrinsic, {ai, bi});
    llvm::Value* raw = ir.CreateExtractValue(rawCall, 0);
    llvm::Value* overflow = ir.CreateExtractValue(rawCall, 1);
    llvm::Value* inRange = ir.CreateAnd(
        ir.CreateICmpSGE(raw, llvm::ConstantInt::get(i64Ty, kMinSmallInt)),
        ir.CreateICmpSLE(raw, llvm::ConstantInt::get(i64Ty, kMaxSmallInt)));
    llvm::Value* valid = ir.CreateAnd(ir.CreateNot(overflow), inRange);
    llvm::Value* tagged =
        ir.CreateOr(ir.CreateShl(raw, llvm::ConstantInt::get(i64Ty, 3)),
                    llvm::ConstantInt::get(i64Ty, kTagInt));
    ir.CreateCondBr(valid, taggedBlock, slowBlock);

    ir.SetInsertPoint(taggedBlock);
    ir.CreateBr(merge);

    ir.SetInsertPoint(slowBlock);
    llvm::Value* slowValue = ir.CreateCall(slow, {a, b});
    ir.CreateBr(merge);

    ir.SetInsertPoint(merge);
    auto* phi = ir.CreatePHI(i64Ty, 2);
    phi->addIncoming(tagged, taggedBlock);
    phi->addIncoming(slowValue, slowBlock);
    return phi;
  }

  llvm::Value* compileShortCircuit(const Expr& expr, Scope& scope) {
    bool isAnd = expr.text == "andalso";
    llvm::Value* lhs = compileExpr(*expr.lhs, scope);

    auto* evalRhs = llvm::BasicBlock::Create(ctx, "bool.rhs", currentFn);
    auto* shortValue = llvm::BasicBlock::Create(ctx, "bool.short", currentFn);
    auto* notTrue = llvm::BasicBlock::Create(ctx, "bool.nottrue", currentFn);
    auto* bad = llvm::BasicBlock::Create(ctx, "bool.bad", currentFn);
    auto* merge = llvm::BasicBlock::Create(ctx, "bool.merge", currentFn);

    llvm::BasicBlock* shortEnd = nullptr;
    llvm::Value* shortResult = nullptr;
    if (isAnd) {
      // true andalso Rhs -> Rhs; false andalso _ -> false
      ir.CreateCondBr(isTrue(lhs), evalRhs, notTrue);
      ir.SetInsertPoint(notTrue);
      ir.CreateCondBr(ir.CreateICmpEQ(lhs, falseValue()), shortValue, bad);
      ir.SetInsertPoint(shortValue);
      shortResult = falseValue();
      shortEnd = ir.GetInsertBlock();
      ir.CreateBr(merge);
    } else {
      // true orelse _ -> true; false orelse Rhs -> Rhs
      ir.CreateCondBr(isTrue(lhs), shortValue, notTrue);
      ir.SetInsertPoint(notTrue);
      ir.CreateCondBr(ir.CreateICmpEQ(lhs, falseValue()), evalRhs, bad);
      ir.SetInsertPoint(shortValue);
      shortResult = trueValue();
      shortEnd = ir.GetInsertBlock();
      ir.CreateBr(merge);
    }

    ir.SetInsertPoint(evalRhs);
    llvm::Value* rhs = compileExpr(*expr.rhs, scope);
    llvm::Value* rhsBool = ir.CreateOr(ir.CreateICmpEQ(rhs, trueValue()),
                                       ir.CreateICmpEQ(rhs, falseValue()));
    llvm::BasicBlock* rhsEnd = ir.GetInsertBlock();
    ir.CreateCondBr(rhsBool, merge, bad);

    ir.SetInsertPoint(bad);
    ir.CreateCall(fBadArg, {stringConstant("boolean expected", true)});
    ir.CreateUnreachable();

    ir.SetInsertPoint(merge);
    auto* phi = ir.CreatePHI(i64Ty, 2);
    phi->addIncoming(shortResult, shortEnd);
    phi->addIncoming(rhs, rhsEnd);
    return phi;
  }

  llvm::Value* compileCall(const Expr& expr, Scope& scope, bool tail) {
    if (!expr.moduleName.empty()) {
      return compileRemoteCall(expr, scope);
    }
    if (expr.callee->kind == Expr::Kind::Atom) {
      return compileAtomCall(expr, scope, tail);
    }

    llvm::Value* callee = compileExpr(*expr.callee, scope);
    std::vector<llvm::Value*> args;
    args.reserve(expr.elems.size());
    for (const auto& arg : expr.elems) args.push_back(compileExpr(*arg, scope));

    llvm::Value* argsArray = nullptr;
    if (!args.empty()) {
      auto* arrayTy = llvm::ArrayType::get(i64Ty, args.size());
      llvm::AllocaInst* slot = createEntryAlloca(arrayTy, "apply.args");
      registerRootArray(slot, args.size());
      llvm::Value* base = ir.CreateInBoundsGEP(
          arrayTy, slot,
          {llvm::ConstantInt::get(i32Ty, 0), llvm::ConstantInt::get(i32Ty, 0)});
      for (size_t i = 0; i < args.size(); ++i) {
        ir.CreateStore(args[i],
                       ir.CreateGEP(i64Ty, base, llvm::ConstantInt::get(i32Ty, i)));
      }
      argsArray = base;
    } else {
      argsArray = llvm::ConstantPointerNull::get(
          llvm::dyn_cast<llvm::PointerType>(ptrTy));
    }

    llvm::CallInst* call = ir.CreateCall(
        fApply, {callee, argsArray,
                 llvm::ConstantInt::get(i32Ty, args.size())});
    if (tail) call->setTailCall(true);
    return call;
  }

  llvm::Value* compileBuiltin(const Expr& expr, const std::string& name,
                              Scope& scope) {
    auto compileArgs = [&]() {
      std::vector<llvm::Value*> values;
      values.reserve(expr.elems.size());
      for (const auto& arg : expr.elems) values.push_back(compileExpr(*arg, scope));
      return values;
    };
    size_t n = expr.elems.size();

    if (name == "self" && n == 0) return ir.CreateCall(fSelf, {});
    if (name == "spawn" && n == 1) {
      return ir.CreateCall(fSpawn, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "spawn_link" && n == 1) {
      return ir.CreateCall(fSpawnLink, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "link" && n == 1) {
      return ir.CreateCall(fLink, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "unlink" && n == 1) {
      return ir.CreateCall(fUnlink, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "process_flag" && n == 2) {
      auto args = compileArgs();
      return ir.CreateCall(fProcessFlag, {args[0], args[1]});
    }
    if (name == "send" && n == 2) {
      auto args = compileArgs();
      return ir.CreateCall(fSend, {args[0], args[1]});
    }
    if (name == "print" && n == 1) {
      return ir.CreateCall(fPrint, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "println" && n == 1) {
      return ir.CreateCall(fPrintln, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "length" && n == 1) {
      return ir.CreateCall(fLength, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "tuple_size" && n == 1) {
      return ir.CreateCall(fTupleSize, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "is_integer" && n == 1) {
      return ir.CreateCall(fIsInteger, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "is_atom" && n == 1) {
      return ir.CreateCall(fIsAtom, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "is_pid" && n == 1) {
      return ir.CreateCall(fIsPid, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "is_float" && n == 1) {
      return ir.CreateCall(fIsFloat, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "is_tuple" && n == 1) {
      return ir.CreateCall(fIsTuple, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "is_list" && n == 1) {
      return ir.CreateCall(fIsList, {compileExpr(*expr.elems[0], scope)});
    }
    if (name == "exit" && n == 1) {
      return ir.CreateCall(fExit, {compileExpr(*expr.elems[0], scope)});
    }
    if ((name == "garbage_collect" || name == "gc") && n == 0) {
      ir.CreateCall(fGcForce, {});
      return atomValue("ok");
    }
    return nullptr;
  }

  llvm::GlobalVariable* resolveRemoteSlot(const Expr& expr) {
    const Module* module = program.findModule(expr.moduleName);
    if (!module) {
      throw EirError("unknown module '" + expr.moduleName + "'", expr.line, 1);
    }
    int arity = static_cast<int>(expr.elems.size());
    if (!module->exportsFunction(expr.remoteName, arity)) {
      throw EirError("function " + expr.moduleName + ":" + expr.remoteName +
                         "/" + std::to_string(arity) + " is not exported",
                     expr.line, 1);
    }
    FuncKey key{module->name, expr.remoteName, arity};
    auto it = exportSlots.find(key);
    if (it == exportSlots.end()) {
      throw EirError("internal error: missing export slot for " +
                         expr.moduleName + ":" + expr.remoteName,
                     expr.line, 1);
    }
    return it->second;
  }

  llvm::Value* compileRemoteCall(const Expr& expr, Scope& scope) {
    std::vector<llvm::Value*> args;
    args.reserve(expr.elems.size());
    for (const auto& arg : expr.elems) args.push_back(compileExpr(*arg, scope));

    llvm::GlobalVariable* slot = resolveRemoteSlot(expr);
    std::vector<llvm::Type*> paramTypes(expr.elems.size(), i64Ty);
    auto* fnType = llvm::FunctionType::get(i64Ty, paramTypes, false);
    llvm::LoadInst* target = ir.CreateLoad(ptrTy, slot);
    target->setAtomic(llvm::AtomicOrdering::Acquire);
    target->setAlignment(llvm::Align(8));
    return ir.CreateCall(fnType, target, args);
  }

  llvm::Value* compileRemoteTailCall(const Expr& expr, Scope& scope) {
    std::vector<llvm::Value*> args;
    args.reserve(expr.elems.size());
    for (const auto& arg : expr.elems) args.push_back(compileExpr(*arg, scope));

    llvm::GlobalVariable* slot = resolveRemoteSlot(expr);
    std::vector<llvm::Type*> paramTypes(expr.elems.size(), i64Ty);
    auto* fnType = llvm::FunctionType::get(i64Ty, paramTypes, false);

    if (roots_.active && fnType == currentFn->getFunctionType()) {
      llvm::Value* token = ir.CreateLoad(i64Ty, roots_.token);
      ir.CreateCall(fRootsLeave, {token});
      llvm::LoadInst* target = ir.CreateLoad(ptrTy, slot);
      target->setAtomic(llvm::AtomicOrdering::Acquire);
      target->setAlignment(llvm::Align(8));
      llvm::CallInst* call = ir.CreateCall(fnType, target, args);
      call->setTailCall(true);
      ir.CreateRet(call);
    } else {
      llvm::LoadInst* target = ir.CreateLoad(ptrTy, slot);
      target->setAtomic(llvm::AtomicOrdering::Acquire);
      target->setAlignment(llvm::Align(8));
      llvm::CallInst* call = ir.CreateCall(fnType, target, args);
      emitReturn(call);
    }
    return nullptr;
  }

  llvm::Value* compileAtomCall(const Expr& expr, Scope& scope, bool tail) {
    const std::string& name = expr.callee->text;
    size_t arity = expr.elems.size();

    if (llvm::Value* builtin = compileBuiltin(expr, name, scope)) {
      return builtin;
    }

    FuncKey key{currentModule->name, name, static_cast<int>(arity)};
    auto it = functionsByKey.find(key);
    if (it == functionsByKey.end()) {
      throw EirError("undefined function " + name + "/" + std::to_string(arity),
                     expr.line, 1);
    }
    llvm::Function* callee = it->second.llvm;

    std::vector<llvm::Value*> args;
    args.reserve(arity);
    for (const auto& arg : expr.elems) args.push_back(compileExpr(*arg, scope));

    llvm::CallInst* call = ir.CreateCall(callee, args);
    if (tail) {
      if (call->getFunctionType() == currentFn->getFunctionType()) {
        call->setTailCallKind(llvm::CallInst::TCK_MustTail);
      } else {
        call->setTailCall(true);
      }
    }
    return call;
  }

  // -------------------------------------------------------------------------
  // case / receive
  // -------------------------------------------------------------------------

  llvm::Value* compileCase(const Expr& expr, Scope& scope, bool tail) {
    llvm::Value* subject = compileExpr(*expr.subject, scope);
    llvm::AllocaInst* subjectSlot = createSlot("case.subject");
    ir.CreateStore(subject, subjectSlot);

    size_t n = expr.clauses.size();
    std::vector<llvm::BasicBlock*> tests;
    std::vector<llvm::BasicBlock*> bodies;
    tests.reserve(n);
    bodies.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      tests.push_back(llvm::BasicBlock::Create(ctx, "case.test", currentFn));
      bodies.push_back(llvm::BasicBlock::Create(ctx, "case.body", currentFn));
    }
    auto* noMatch = llvm::BasicBlock::Create(ctx, "case.nomatch", currentFn);
    llvm::AllocaInst* resultSlot = nullptr;
    llvm::BasicBlock* merge = nullptr;
    if (!tail) {
      resultSlot = createSlot("case.result");
      merge = llvm::BasicBlock::Create(ctx, "case.merge", currentFn);
    }

    ir.CreateBr(tests[0]);

    for (size_t i = 0; i < n; ++i) {
      ir.SetInsertPoint(tests[i]);
      Scope clauseScope = scope;
      llvm::BasicBlock* next = (i + 1 < n) ? tests[i + 1] : noMatch;
      emitPattern(*expr.clauses[i].pattern, loadAddr(subjectSlot), clauseScope,
                  next);

      if (expr.clauses[i].guard) {
        validateGuardExpr(expr.clauses[i].guard.get());
        llvm::Value* guard =
            compileExpr(*expr.clauses[i].guard, clauseScope);
        ir.CreateCondBr(isTrue(guard), bodies[i], next);
      } else {
        ir.CreateBr(bodies[i]);
      }

      ir.SetInsertPoint(bodies[i]);
      if (tail) {
        compileBodyReturning(expr.clauses[i].body, clauseScope);
      } else {
        llvm::Value* value = compileBodyValue(expr.clauses[i].body, clauseScope);
        ir.CreateStore(value, resultSlot);
        ir.CreateBr(merge);
      }
    }

    ir.SetInsertPoint(noMatch);
    ir.CreateCall(fCaseClause, {});
    ir.CreateUnreachable();

    if (tail) return nullptr;
    ir.SetInsertPoint(merge);
    return loadAddr(resultSlot);
  }

  static void collectNewPatternVars(const Pattern& pattern, const Scope& outer,
                                    std::vector<std::string>& out,
                                    std::set<std::string>& seen) {
    if (pattern.kind == Pattern::Kind::Var) {
      if (!outer.find(pattern.text) && seen.insert(pattern.text).second) {
        out.push_back(pattern.text);
      }
    }
    for (const auto& elem : pattern.elems) {
      collectNewPatternVars(*elem, outer, out, seen);
    }
    if (pattern.tail) collectNewPatternVars(*pattern.tail, outer, out, seen);
  }

  void fillOuterArray(const Scope& scope, const RecvPlan& plan,
                      llvm::Value* outerBase) {
    for (size_t i = 0; i < plan.outerNames.size(); ++i) {
      const Binding* binding = scope.find(plan.outerNames[i]);
      ir.CreateStore(load(binding),
                     ir.CreateGEP(i64Ty, outerBase,
                                  llvm::ConstantInt::get(i32Ty, i)));
    }
  }

  llvm::Function* buildReceivePredicate(const Expr& expr, const RecvPlan& plan) {
    auto* fnType = llvm::FunctionType::get(
        i32Ty, {i64Ty, ptrTy, ptrTy}, false);
    auto* pred = llvm::Function::Create(
        fnType, llvm::GlobalValue::InternalLinkage,
        "eir_recv_pred_" + std::to_string(recvCounter++), mod.get());
    pred->setCallingConv(llvm::CallingConv::C);

    llvm::Function* savedFn = currentFn;
    auto savedIP = ir.saveIP();
    RootCtx savedRoots = std::move(roots_);
    roots_ = RootCtx{};
    currentFn = pred;

    auto* entry = llvm::BasicBlock::Create(ctx, "entry", pred);
    auto* prologue = llvm::BasicBlock::Create(ctx, "prologue", pred);
    ir.SetInsertPoint(entry);
    ir.CreateBr(prologue);
    roots_.active = true;
    roots_.prologue = prologue;
    roots_.token = createEntryAlloca(i64Ty, "roots.token");
    llvm::AllocaInst* msgSlot = createSlot("msg");

    size_t n = expr.clauses.size();
    std::vector<llvm::BasicBlock*> tests;
    tests.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      tests.push_back(llvm::BasicBlock::Create(ctx, "recv.test", pred));
    }
    auto* noMatch = llvm::BasicBlock::Create(ctx, "recv.nomatch", pred);

    llvm::Value* binds = pred->getArg(1);
    llvm::Value* outer = pred->getArg(2);

    for (size_t i = 0; i < n; ++i) {
      ir.SetInsertPoint(tests[i]);
      Scope scope;
      for (size_t j = 0; j < plan.outerNames.size(); ++j) {
        llvm::Value* addr = ir.CreateGEP(
            i64Ty, outer, llvm::ConstantInt::get(i32Ty, j));
        scope.add(plan.outerNames[j], addr, true);
      }
      for (const auto& nv : plan.clauses[i].newVars) {
        llvm::Value* addr = ir.CreateGEP(
            i64Ty, binds, llvm::ConstantInt::get(i32Ty, nv.second));
        scope.add(nv.first, addr, false);
      }

      llvm::BasicBlock* next = (i + 1 < n) ? tests[i + 1] : noMatch;
      emitPattern(*expr.clauses[i].pattern, loadAddr(msgSlot), scope, next);

      auto* matched = llvm::BasicBlock::Create(ctx, "recv.matched", pred);
      if (expr.clauses[i].guard) {
        validateGuardExpr(expr.clauses[i].guard.get());
        llvm::Value* guard = compileExpr(*expr.clauses[i].guard, scope);
        ir.CreateCondBr(isTrue(guard), matched, next);
      } else {
        ir.CreateBr(matched);
      }
      ir.SetInsertPoint(matched);
      emitPredicateReturn(llvm::ConstantInt::get(i32Ty, i + 1));
    }

    ir.SetInsertPoint(noMatch);
    emitPredicateReturn(llvm::ConstantInt::get(i32Ty, 0));

    finishRootSetup(
        prologue,
        [&]() { ir.CreateStore(pred->getArg(0), msgSlot); },
        false, false, tests[0]);

    roots_ = std::move(savedRoots);
    currentFn = savedFn;
    ir.restoreIP(savedIP);
    return pred;
  }

  llvm::Value* compileReceive(const Expr& expr, Scope& scope, bool tail) {
    RecvPlan plan;
    for (const auto& binding : scope.vars) plan.outerNames.push_back(binding.name);

    for (const auto& clause : expr.clauses) {
      RecvClausePlan cp;
      std::vector<std::string> names;
      std::set<std::string> seen;
      collectNewPatternVars(*clause.pattern, scope, names, seen);
      for (const auto& name : names) {
        cp.newVars.emplace_back(name, plan.totalBinds++);
      }
      plan.clauses.push_back(std::move(cp));
    }

    auto* bindsTy = llvm::ArrayType::get(i64Ty, plan.totalBinds);
    llvm::AllocaInst* bindsSlot = createEntryAlloca(bindsTy, "recv.binds");
    registerRootArray(bindsSlot, plan.totalBinds);
    llvm::Value* bindsBase = ir.CreateInBoundsGEP(
        bindsTy, bindsSlot,
        {llvm::ConstantInt::get(i32Ty, 0), llvm::ConstantInt::get(i32Ty, 0)});

    auto* outerTy = llvm::ArrayType::get(i64Ty, plan.outerNames.size());
    llvm::AllocaInst* outerSlot = createEntryAlloca(outerTy, "recv.outer");
    registerRootArray(outerSlot, plan.outerNames.size());
    llvm::Value* outerBase = ir.CreateInBoundsGEP(
        outerTy, outerSlot,
        {llvm::ConstantInt::get(i32Ty, 0), llvm::ConstantInt::get(i32Ty, 0)});
    fillOuterArray(scope, plan, outerBase);

    llvm::AllocaInst* clauseSlot = createEntryAlloca(i32Ty, "recv.clause");
    llvm::Function* predicate = buildReceivePredicate(expr, plan);

    ir.CreateCall(fReceive,
                  {predicate, bindsBase,
                   llvm::ConstantInt::get(i32Ty, plan.totalBinds), outerBase,
                   llvm::ConstantInt::get(i32Ty, plan.outerNames.size()),
                   clauseSlot});

    size_t n = expr.clauses.size();
    std::vector<llvm::BasicBlock*> bodies;
    bodies.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      bodies.push_back(llvm::BasicBlock::Create(ctx, "recv.body", currentFn));
    }
    auto* unreachable = llvm::BasicBlock::Create(ctx, "recv.dead", currentFn);
    auto* merge = tail ? nullptr
                       : llvm::BasicBlock::Create(ctx, "recv.merge", currentFn);
    llvm::AllocaInst* resultSlot = tail ? nullptr : createSlot("recv.result");

    llvm::Value* clauseIndex = ir.CreateLoad(i32Ty, clauseSlot);
    llvm::SwitchInst* sw = ir.CreateSwitch(clauseIndex, unreachable, n);
    for (size_t i = 0; i < n; ++i) {
      sw->addCase(
          llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(i32Ty, i + 1)),
          bodies[i]);
    }

    ir.SetInsertPoint(unreachable);
    ir.CreateUnreachable();

    for (size_t i = 0; i < n; ++i) {
      ir.SetInsertPoint(bodies[i]);
      Scope bodyScope = scope;
      for (const auto& nv : plan.clauses[i].newVars) {
        llvm::Value* addr = ir.CreateGEP(
            i64Ty, bindsBase, llvm::ConstantInt::get(i32Ty, nv.second));
        bodyScope.add(nv.first, addr, true);
      }
      if (tail) {
        compileBodyReturning(expr.clauses[i].body, bodyScope);
      } else {
        llvm::Value* value = compileBodyValue(expr.clauses[i].body, bodyScope);
        ir.CreateStore(value, resultSlot);
        ir.CreateBr(merge);
      }
    }

    if (tail) return nullptr;
    ir.SetInsertPoint(merge);
    return loadAddr(resultSlot);
  }

  // -------------------------------------------------------------------------
  // fun / fun ref
  // -------------------------------------------------------------------------

  llvm::Value* compileFun(const Expr& expr, Scope& scope) {
    size_t id = lambdaCounter++;
    std::string bodyName = "eir_lambda_" + std::to_string(id);
    std::string thunkName = "eir_lambda_thunk_" + std::to_string(id);

    std::vector<Binding> captures = scope.vars;
    std::vector<llvm::Value*> captureValues;
    captureValues.reserve(captures.size());
    for (const auto& binding : captures) captureValues.push_back(load(&binding));
    llvm::Value* env = tupleFromValues(captureValues);

    llvm::Function* savedFn = currentFn;
    auto savedIP = ir.saveIP();

    // Thunk: Value(Value env, Value* args)
    auto* thunkType = llvm::FunctionType::get(i64Ty, {i64Ty, ptrTy}, false);
    auto* thunk = llvm::Function::Create(
        thunkType, llvm::GlobalValue::InternalLinkage, thunkName, mod.get());
    thunk->setCallingConv(llvm::CallingConv::C);

    // Body: Value(Value env, Value a0..aN)
    std::vector<llvm::Type*> bodyParams(1 + expr.params.size(), i64Ty);
    auto* bodyType = llvm::FunctionType::get(i64Ty, bodyParams, false);
    auto* bodyFn = llvm::Function::Create(
        bodyType, llvm::GlobalValue::InternalLinkage, bodyName, mod.get());
    bodyFn->setCallingConv(llvm::CallingConv::C);

    {
      llvm::Function* savedBodyFn = currentFn;
      auto savedBodyIP = ir.saveIP();
      RootCtx savedBodyRoots = std::move(roots_);
      roots_ = RootCtx{};
      currentFn = bodyFn;

      auto* entry = llvm::BasicBlock::Create(ctx, "entry", bodyFn);
      auto* prologue = llvm::BasicBlock::Create(ctx, "prologue", bodyFn);
      auto* bodyStart = llvm::BasicBlock::Create(ctx, "body", bodyFn);
      ir.SetInsertPoint(entry);
      ir.CreateBr(prologue);

      roots_.active = true;
      roots_.prologue = prologue;
      roots_.token = createEntryAlloca(i64Ty, "roots.token");

      llvm::AllocaInst* envSlot = createSlot("env");
      std::vector<llvm::AllocaInst*> paramSlots;
      std::vector<llvm::AllocaInst*> captureSlots;
      Scope lambdaScope;
      // Captures are added first so parameters shadow outer variables.
      for (size_t i = 0; i < captures.size(); ++i) {
        llvm::AllocaInst* slot = createSlot(captures[i].name);
        captureSlots.push_back(slot);
        lambdaScope.add(captures[i].name, slot, true);
      }
      for (size_t i = 0; i < expr.params.size(); ++i) {
        llvm::AllocaInst* slot = createSlot(expr.params[i]);
        paramSlots.push_back(slot);
        lambdaScope.add(expr.params[i], slot, true);
      }

      ir.SetInsertPoint(bodyStart);
      compileBodyReturning(expr.body, lambdaScope);

      finishRootSetup(
          prologue,
          [&]() {
            llvm::Value* envArg = bodyFn->getArg(0);
            ir.CreateStore(envArg, envSlot);
            llvm::Value* envObj = objectPtr(ir.CreateLoad(i64Ty, envSlot));
            for (size_t i = 0; i < captureSlots.size(); ++i) {
              ir.CreateStore(loadField(envObj, 8 + i * 8), captureSlots[i]);
            }
            for (size_t i = 0; i < paramSlots.size(); ++i) {
              ir.CreateStore(bodyFn->getArg(i + 1), paramSlots[i]);
            }
          },
          true, true, bodyStart);

      roots_ = std::move(savedBodyRoots);
      currentFn = savedBodyFn;
      ir.restoreIP(savedBodyIP);
    }

    {
      auto* entry = llvm::BasicBlock::Create(ctx, "entry", thunk);
      currentFn = thunk;
      ir.SetInsertPoint(entry);
      std::vector<llvm::Value*> args;
      args.push_back(thunk->getArg(0));
      for (size_t i = 0; i < expr.params.size(); ++i) {
        llvm::Value* addr = ir.CreateGEP(
            i64Ty, thunk->getArg(1), llvm::ConstantInt::get(i32Ty, i));
        args.push_back(loadAddr(addr));
      }
      ir.CreateRet(ir.CreateCall(bodyFn, args));
    }

    currentFn = savedFn;
    ir.restoreIP(savedIP);

    return ir.CreateCall(
        fClosureNew,
        {thunk, llvm::ConstantInt::get(i32Ty, expr.params.size()), env});
  }

  llvm::Function* getFunRefThunk(const std::string& name, int arity, int line) {
    FuncKey key{currentModule->name, name, arity};
    auto it = fnRefThunks.find(key);
    if (it != fnRefThunks.end()) return it->second;

    auto fnIt = functionsByKey.find(key);
    if (fnIt == functionsByKey.end()) {
      throw EirError("undefined function " + name + "/" + std::to_string(arity),
                     line, 1);
    }
    llvm::Function* target = fnIt->second.llvm;
    auto* thunkType = llvm::FunctionType::get(i64Ty, {i64Ty, ptrTy}, false);
    auto* thunk = llvm::Function::Create(
        thunkType, llvm::GlobalValue::InternalLinkage,
        "eir_funref_" + std::to_string(fnRefThunks.size()), mod.get());
    thunk->setCallingConv(llvm::CallingConv::C);

    llvm::Function* savedFn = currentFn;
    auto savedIP = ir.saveIP();
    currentFn = thunk;
    auto* entry = llvm::BasicBlock::Create(ctx, "entry", thunk);
    ir.SetInsertPoint(entry);
    std::vector<llvm::Value*> args;
    for (int i = 0; i < arity; ++i) {
      llvm::Value* addr = ir.CreateGEP(
          i64Ty, thunk->getArg(1), llvm::ConstantInt::get(i32Ty, i));
      args.push_back(loadAddr(addr));
    }
    ir.CreateRet(ir.CreateCall(target, args));
    currentFn = savedFn;
    ir.restoreIP(savedIP);
    fnRefThunks[key] = thunk;
    return thunk;
  }

  llvm::Value* compileFunRef(const Expr& expr, Scope& scope) {
    (void)scope;
    llvm::Function* thunk = getFunRefThunk(expr.funName, expr.funArity, expr.line);
    return ir.CreateCall(
        fClosureNew,
        {thunk, llvm::ConstantInt::get(i32Ty, expr.funArity), nilValue()});
  }

  // -------------------------------------------------------------------------
  // Return-position compilation (guarantees tail calls)
  // -------------------------------------------------------------------------

  bool isBuiltinCall(const std::string& name, size_t n) const {
    return (name == "self" && n == 0) ||
           (name == "spawn" && n == 1) ||
           (name == "spawn_link" && n == 1) ||
           (name == "link" && n == 1) ||
           (name == "unlink" && n == 1) ||
           (name == "process_flag" && n == 2) ||
           (name == "send" && n == 2) ||
           (name == "print" && n == 1) ||
           (name == "println" && n == 1) ||
           (name == "length" && n == 1) ||
           (name == "tuple_size" && n == 1) ||
           (name == "is_integer" && n == 1) ||
           (name == "is_atom" && n == 1) ||
           (name == "is_pid" && n == 1) ||
           (name == "is_float" && n == 1) ||
           (name == "is_tuple" && n == 1) ||
           (name == "is_list" && n == 1) ||
           (name == "exit" && n == 1) ||
           ((name == "garbage_collect" || name == "gc") && n == 0);
  }

  bool compileDirectTailCall(const Expr& expr, Scope& scope) {
    if (!expr.moduleName.empty()) {
      compileRemoteTailCall(expr, scope);
      return true;
    }
    if (!expr.callee || expr.callee->kind != Expr::Kind::Atom) return false;
    const std::string& name = expr.callee->text;
    size_t arity = expr.elems.size();
    if (isBuiltinCall(name, arity)) return false;

    auto it = functionsByKey.find(
        {currentModule->name, name, static_cast<int>(arity)});
    if (it == functionsByKey.end()) {
      throw EirError("undefined function " + name + "/" +
                         std::to_string(arity),
                     expr.line, 1);
    }
    llvm::Function* callee = it->second.llvm;
    std::vector<llvm::Value*> args;
    args.reserve(arity);
    for (const auto& arg : expr.elems) args.push_back(compileExpr(*arg, scope));

    if (callee->getFunctionType() == currentFn->getFunctionType()) {
      // The callee stores its arguments into root slots before its first GC,
      // so it is safe to pop the caller frame before transferring control.
      if (roots_.active) {
        llvm::Value* token = ir.CreateLoad(i64Ty, roots_.token);
        ir.CreateCall(fRootsLeave, {token});
      }
      llvm::CallInst* call = ir.CreateCall(callee, args);
      call->setTailCallKind(llvm::CallInst::TCK_MustTail);
      ir.CreateRet(call);
    } else {
      llvm::CallInst* call = ir.CreateCall(callee, args);
      emitReturn(call);
    }
    return true;
  }

  void compileReturning(const Expr& expr, Scope& scope) {
    switch (expr.kind) {
      case Expr::Kind::Case:
        compileCase(expr, scope, true);
        return;
      case Expr::Kind::Receive:
        compileReceive(expr, scope, true);
        return;
      case Expr::Kind::Block:
        compileBodyReturning(expr.elems, scope);
        return;
      case Expr::Kind::Call:
        if (compileDirectTailCall(expr, scope)) return;
        break;
      default:
        break;
    }
    llvm::Value* value = compileExpr(expr, scope);
    emitReturn(value);
  }

  // -------------------------------------------------------------------------
  // Function bodies
  // -------------------------------------------------------------------------

  bool exprNeedsRoots(const Expr& expr, const Module& module,
                      std::vector<FuncKey>& edges) {
    switch (expr.kind) {
      case Expr::Kind::Fun:
      case Expr::Kind::FunRef:
      case Expr::Kind::Float:
      case Expr::Kind::String:
        // Closure/env/boxed-float/string-list allocation.
        return true;
      case Expr::Kind::Tuple:
      case Expr::Kind::List: {
        bool need = true;
        for (const auto& elem : expr.elems) {
          need |= exprNeedsRoots(*elem, module, edges);
        }
        if (expr.listTail) need |= exprNeedsRoots(*expr.listTail, module, edges);
        return need;
      }
      case Expr::Kind::Receive: {
        for (const auto& clause : expr.clauses) {
          if (clause.guard) exprNeedsRoots(*clause.guard, module, edges);
          for (const auto& e : clause.body) exprNeedsRoots(*e, module, edges);
        }
        return true;
      }
      case Expr::Kind::Call: {
        bool need = false;
        if (!expr.moduleName.empty()) {
          // Hot-swapped remote code is an unknown GC boundary.
          need = true;
        } else if (expr.callee && expr.callee->kind == Expr::Kind::Atom) {
          const std::string& name = expr.callee->text;
          int arity = static_cast<int>(expr.elems.size());
          if (isBuiltinCall(name, arity)) {
            if (name == "garbage_collect" || name == "gc") need = true;
          } else {
            FuncKey key{module.name, name, arity};
            if (functionsByKey.count(key)) edges.push_back(key);
          }
        } else {
          need = true;  // arbitrary closure: may receive / GC
          if (expr.callee) {
            need |= exprNeedsRoots(*expr.callee, module, edges);
          }
        }
        for (const auto& arg : expr.elems) {
          need |= exprNeedsRoots(*arg, module, edges);
        }
        return need;
      }
      case Expr::Kind::Match:
        return exprNeedsRoots(*expr.rhs, module, edges);
      case Expr::Kind::Unary: {
        bool need = expr.text == "-";  // may allocate a boxed float
        need |= exprNeedsRoots(*expr.lhs, module, edges);
        return need;
      }
      case Expr::Kind::Binary: {
        bool need = expr.text == "/";  // '/' always returns a boxed float
        need |= exprNeedsRoots(*expr.lhs, module, edges);
        need |= exprNeedsRoots(*expr.rhs, module, edges);
        return need;
      }
      case Expr::Kind::Case: {
        bool need = exprNeedsRoots(*expr.subject, module, edges);
        for (const auto& clause : expr.clauses) {
          if (clause.guard) {
            need |= exprNeedsRoots(*clause.guard, module, edges);
          }
          for (const auto& e : clause.body) {
            need |= exprNeedsRoots(*e, module, edges);
          }
        }
        return need;
      }
      case Expr::Kind::Block: {
        bool need = false;
        for (const auto& e : expr.elems) {
          need |= exprNeedsRoots(*e, module, edges);
        }
        return need;
      }
      default:
        return false;
    }
  }

  void computeFunctionEffects() {
    for (const auto& module : program.modules) {
      for (const auto& fn : module.functions) {
        FuncKey key{module.name, fn.name, fn.arity};
        bool need = false;
        std::vector<FuncKey> edges;
        for (const auto& clause : fn.clauses) {
          if (clause.guard) {
            need |= exprNeedsRoots(*clause.guard, module, edges);
          }
          for (const auto& e : clause.body) {
            need |= exprNeedsRoots(*e, module, edges);
          }
        }
        functionNeedsRoots[key] = need;
        callEdges[key] = std::move(edges);
      }
    }

    bool changed = true;
    while (changed) {
      changed = false;
      for (auto& item : functionNeedsRoots) {
        if (item.second) continue;
        for (const auto& callee : callEdges[item.first]) {
          auto it = functionNeedsRoots.find(callee);
          if (it != functionNeedsRoots.end() && it->second) {
            item.second = true;
            changed = true;
            break;
          }
        }
      }
    }
  }

  void validateGuardExpr(const Expr* expr) {
    if (!expr) return;
    if (expr->kind == Expr::Kind::Receive) {
      throw EirError("receive is not allowed inside a guard", expr->line, 1);
    }
    if (expr->kind == Expr::Kind::Match) {
      throw EirError("match binding is not allowed inside a guard", expr->line,
                     1);
    }
    if (expr->kind == Expr::Kind::Binary && expr->text == "!") {
      throw EirError("send is not allowed inside a guard", expr->line, 1);
    }
    if (expr->kind == Expr::Kind::Call && expr->callee &&
        expr->callee->kind == Expr::Kind::Atom && expr->moduleName.empty()) {
      const std::string& name = expr->callee->text;
      size_t arity = expr->elems.size();
      bool unsafe =
          (name == "spawn" && arity == 1) ||
          (name == "spawn_link" && arity == 1) ||
          (name == "send" && arity == 2) ||
          (name == "link" && arity == 1) ||
          (name == "unlink" && arity == 1) ||
          (name == "process_flag" && arity == 2) ||
          (name == "exit" && arity == 1) ||
          ((name == "garbage_collect" || name == "gc") && arity == 0);
      if (unsafe) {
        throw EirError("'" + name + "' is not allowed inside a guard",
                       expr->line, 1);
      }
    }
    validateGuardExpr(expr->lhs.get());
    validateGuardExpr(expr->rhs.get());
    validateGuardExpr(expr->callee.get());
    validateGuardExpr(expr->listTail.get());
    validateGuardExpr(expr->subject.get());
    for (const auto& elem : expr->elems) validateGuardExpr(elem.get());
    for (const auto& e : expr->body) validateGuardExpr(e.get());
    for (const auto& clause : expr->clauses) {
      validateGuardExpr(clause.guard.get());
      for (const auto& e : clause.body) validateGuardExpr(e.get());
    }
  }

  void compileFunction(const Module& module, const Function& fn, llvm::Function* lf) {
    llvm::Function* savedFn = currentFn;
    auto savedIP = ir.saveIP();
    RootCtx savedRoots = std::move(roots_);
    const Module* savedModule = currentModule;
    roots_ = RootCtx{};
    currentFn = lf;
    currentModule = &module;

    auto* entry = llvm::BasicBlock::Create(ctx, "entry", lf);
    auto* prologue = llvm::BasicBlock::Create(ctx, "prologue", lf);
    ir.SetInsertPoint(entry);
    ir.CreateBr(prologue);

    roots_.active = true;
    roots_.prologue = prologue;
    roots_.token = createEntryAlloca(i64Ty, "roots.token");

    bool needsRoots =
        functionNeedsRoots.at({module.name, fn.name, fn.arity});
    roots_.active = needsRoots;
    if (!needsRoots) roots_.token = nullptr;

    std::vector<llvm::AllocaInst*> argSlots;
    argSlots.reserve(static_cast<size_t>(fn.arity));
    for (int i = 0; i < fn.arity; ++i) {
      argSlots.push_back(createSlot("arg" + std::to_string(i)));
    }

    size_t n = fn.clauses.size();
    std::vector<llvm::BasicBlock*> tests;
    tests.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      tests.push_back(llvm::BasicBlock::Create(ctx, "clause", lf));
    }
    auto* noMatch = llvm::BasicBlock::Create(ctx, "no_match", lf);

    for (size_t i = 0; i < n; ++i) {
      ir.SetInsertPoint(tests[i]);
      Scope scope;
      llvm::BasicBlock* next = (i + 1 < n) ? tests[i + 1] : noMatch;
      for (size_t p = 0; p < static_cast<size_t>(fn.arity); ++p) {
        emitPattern(*fn.clauses[i].patterns[p], loadAddr(argSlots[p]), scope,
                    next);
      }

      auto* body = llvm::BasicBlock::Create(ctx, "body", lf);
      if (fn.clauses[i].guard) {
        validateGuardExpr(fn.clauses[i].guard.get());
        llvm::Value* guard = compileExpr(*fn.clauses[i].guard, scope);
        ir.CreateCondBr(isTrue(guard), body, next);
      } else {
        ir.CreateBr(body);
      }
      ir.SetInsertPoint(body);
      compileBodyReturning(fn.clauses[i].body, scope);
    }

    ir.SetInsertPoint(noMatch);
    llvm::Value* moduleStr = stringConstant(module.name, true);
    llvm::Value* fnStr = stringConstant(fn.name, true);
    ir.CreateCall(fFunctionClause,
                  {moduleStr, fnStr,
                   llvm::ConstantInt::get(i32Ty, fn.arity)});
    ir.CreateUnreachable();

    if (needsRoots) {
      finishRootSetup(
          prologue,
          [&]() {
            for (int i = 0; i < fn.arity; ++i) {
              ir.CreateStore(lf->getArg(i), argSlots[i]);
            }
          },
          true, true, tests[0]);
    } else {
      ir.SetInsertPoint(prologue);
      for (int i = 0; i < fn.arity; ++i) {
        ir.CreateStore(lf->getArg(i), argSlots[i]);
      }
      ir.CreateCall(fTick, {});
      ir.CreateBr(tests[0]);
    }

    roots_ = std::move(savedRoots);
    currentFn = savedFn;
    currentModule = savedModule;
    ir.restoreIP(savedIP);
  }

  // -------------------------------------------------------------------------
  // Module entry
  // -------------------------------------------------------------------------

  void emitAtomTable() {
    std::vector<llvm::Constant*> pointers;
    pointers.reserve(atoms.size());
    for (const auto& atom : atoms) {
      pointers.push_back(stringConstant(atom, true));
    }
    auto* arrayTy = llvm::ArrayType::get(ptrTy, atoms.size());
    auto* init = llvm::ConstantArray::get(arrayTy, pointers);
    auto* gv = new llvm::GlobalVariable(
        *mod, arrayTy, true, llvm::GlobalValue::PrivateLinkage, init, "eir_atoms");
    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    atomTable = gv;
  }

  const Module* chooseEntryModule() {
    if (!entryModuleName.empty()) {
      const Module* module = program.findModule(entryModuleName);
      if (!module) {
        throw EirError("unknown entry module '" + entryModuleName + "'", 0, 0);
      }
      if (!module->findFunction("main", 0) && !module->findFunction("main", 1)) {
        EirError error("entry module must define main/0 or main/1", 0, 0);
        error.file = module->sourceFile;
        throw error;
      }
      return module;
    }

    const Module* found = nullptr;
    for (const auto& module : program.modules) {
      if (module.findFunction("main", 0) || module.findFunction("main", 1)) {
        if (found) {
          throw EirError(
              "multiple modules define main/0 or main/1; use -main <module>", 0,
              0);
        }
        found = &module;
      }
    }
    if (!found) {
      throw EirError("no module defines main/0 or main/1", 0, 0);
    }
    return found;
  }

  void emitExportRegistration() {
    auto* fnType = llvm::FunctionType::get(
        llvm::Type::getVoidTy(ctx), {}, false);
    auto* fn = llvm::Function::Create(
        fnType, llvm::GlobalValue::InternalLinkage, "eir_register_exports",
        mod.get());
    auto* block = llvm::BasicBlock::Create(ctx, "entry", fn);
    ir.SetInsertPoint(block);
    for (const auto& item : exportSlots) {
      const std::string& moduleName = std::get<0>(item.first);
      const std::string& functionName = std::get<1>(item.first);
      int arity = std::get<2>(item.first);
      ir.CreateCall(fRegisterExport,
                    {stringConstant(moduleName, true),
                     stringConstant(functionName, true),
                     llvm::ConstantInt::get(i32Ty, arity), item.second});
    }
    ir.CreateRetVoid();
  }

  void emitEntryAndMain() {
    auto main0 = functionsByKey.find({entryModule->name, "main", 0});
    auto main1 = functionsByKey.find({entryModule->name, "main", 1});
    if (main0 == functionsByKey.end() && main1 == functionsByKey.end()) {
      EirError error("entry module must define main/0 or main/1", 0, 0);
      error.file = entryModule->sourceFile;
      throw error;
    }
    llvm::Function* userMain = main0 != functionsByKey.end()
                                   ? main0->second.llvm
                                   : main1->second.llvm;

    auto* entryType = llvm::FunctionType::get(i64Ty, {}, false);
    auto* entryFn = llvm::Function::Create(
        entryType, llvm::GlobalValue::ExternalLinkage, "eir_entry", mod.get());
    auto* entryBlock = llvm::BasicBlock::Create(ctx, "entry", entryFn);
    ir.SetInsertPoint(entryBlock);
    if (main0 != functionsByKey.end()) {
      ir.CreateRet(ir.CreateCall(userMain, {}));
    } else {
      llvm::Value* args = ir.CreateCall(fArgs, {});
      ir.CreateRet(ir.CreateCall(userMain, {args}));
    }

    emitAtomTable();
    emitExportRegistration();

    auto* mainType = llvm::FunctionType::get(i32Ty, {i32Ty, ptrTy}, false);
    auto* mainFn = llvm::Function::Create(
        mainType, llvm::GlobalValue::ExternalLinkage, "main", mod.get());
    auto* mainBlock = llvm::BasicBlock::Create(ctx, "entry", mainFn);
    ir.SetInsertPoint(mainBlock);

    auto* registerFn = mod->getFunction("eir_register_exports");
    ir.CreateCall(llvm::FunctionCallee(registerFn), {});

    llvm::Constant* zero = llvm::ConstantInt::get(i32Ty, 0);
    llvm::Constant* atomIndices[2] = {zero, zero};
    llvm::Constant* atomsPtr = llvm::ConstantExpr::getInBoundsGetElementPtr(
        atomTable->getValueType(), atomTable, atomIndices);

    llvm::Value* result = ir.CreateCall(
        fBoot,
        {mainFn->getArg(0), mainFn->getArg(1), atomsPtr,
         llvm::ConstantInt::get(i64Ty, atoms.size()), entryFn});
    ir.CreateRet(result);
  }

  void generate() {
    initTypes();
    collectAtoms();
    declareRuntime();
    declareUserFunctions();
    computeFunctionEffects();
    entryModule = chooseEntryModule();
    mod->setSourceFileName(entryModule->sourceFile);
    mod->setModuleIdentifier(entryModule->name + ".eir");

    for (const auto& module : program.modules) {
      for (const auto& fn : module.functions) {
        auto it = functionsByKey.find({module.name, fn.name, fn.arity});
        if (it == functionsByKey.end()) {
          throw EirError("internal error: missing function declaration", fn.line,
                         1);
        }
        try {
          compileFunction(module, fn, it->second.llvm);
        } catch (EirError& error) {
          if (error.file.empty()) error.file = module.sourceFile;
          throw;
        }
      }
    }
    emitEntryAndMain();

    std::string error;
    llvm::raw_string_ostream os(error);
    if (llvm::verifyModule(*mod, &os)) {
      throw EirError("internal IR verification failed:\n" + os.str(), 0, 0);
    }
  }

  // -------------------------------------------------------------------------
  // State
  // -------------------------------------------------------------------------

  Program& program;
  std::string entryModuleName;
  const Module* entryModule = nullptr;
  const Module* currentModule = nullptr;
  llvm::LLVMContext ctx;
  std::unique_ptr<llvm::Module> mod;
  llvm::IRBuilder<> ir{ctx};

  llvm::Type* i1Ty = nullptr;
  llvm::Type* i8Ty = nullptr;
  llvm::Type* i32Ty = nullptr;
  llvm::Type* i64Ty = nullptr;
  llvm::Type* doubleTy = nullptr;
  llvm::Type* ptrTy = nullptr;

  std::vector<std::string> atoms;
  std::unordered_map<std::string, uint32_t> atomIds;
  std::map<FuncKey, FunctionInfo> functionsByKey;
  std::map<FuncKey, llvm::GlobalVariable*> exportSlots;
  std::map<FuncKey, llvm::Function*> fnRefThunks;
  std::map<FuncKey, bool> functionNeedsRoots;
  std::map<FuncKey, std::vector<FuncKey>> callEdges;
  std::unordered_map<std::string, llvm::Constant*> cStringGlobals;
  std::unordered_map<std::string, llvm::Constant*> rawStringGlobals;
  llvm::GlobalVariable* atomTable = nullptr;
  llvm::Function* currentFn = nullptr;
  RootCtx roots_;
  size_t lambdaCounter = 0;
  size_t recvCounter = 0;

  llvm::FunctionCallee fTick, fBoot, fSelf, fArgs, fSend, fSpawn, fSpawnLink;
  llvm::FunctionCallee fLink, fUnlink, fProcessFlag, fApply, fReceive;
  llvm::FunctionCallee fGcPoint, fGcForce, fRootsEnter, fRootsLeave;
  llvm::FunctionCallee fRegisterExport;
  llvm::FunctionCallee fTupleAlloc, fCons, fFloatNew, fStringNew, fClosureNew;
  llvm::FunctionCallee fAdd, fSub, fMul, fDiv, fIntDiv, fRem, fNeg;
  llvm::FunctionCallee fEqual, fExactEqual, fNotEqual, fLt, fLe, fGt, fGe, fNot;
  llvm::FunctionCallee fMatchFloat;
  llvm::FunctionCallee fPrint, fPrintln, fLength, fTupleSize;
  llvm::FunctionCallee fIsInteger, fIsAtom, fIsPid, fIsFloat, fIsTuple, fIsList;
  llvm::FunctionCallee fFunctionClause, fCaseClause, fBadMatch, fBadArg, fExit;
};

CodeGenerator::CodeGenerator(Program& program, std::string entryModule)
    : impl_(std::make_unique<Impl>(program, std::move(entryModule))) {}

CodeGenerator::~CodeGenerator() = default;

llvm::Module* CodeGenerator::generate() {
  impl_->generate();
  return impl_->mod.get();
}

}  // namespace eir
