#include "Verification/SymAbsAI/Core/Foundation/MemoryModel.h"

#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/Z3APIExtension.h"

#include <llvm/IR/DataLayout.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>

namespace {
z3::expr extractByte(unsigned idx, z3::expr e) {
  return z3_ext::extract(8 * idx + 7, 8 * idx, e);
}

z3::expr makeDummyBVConst(z3::context &ctx, unsigned int bits) {
  static uint64_t id = 0;

  std::string name("__MM_Dummy_BV_Variable_");
  name = name + std::to_string(id++);

  return ctx.bv_const(name.c_str(), bits);
}

z3::expr makeDummyIntConst(z3::context &ctx) {
  static uint64_t id = 0;

  std::string name("__MM_Dummy_Int_Variable_");
  name = name + std::to_string(id++);

  return ctx.int_const(name.c_str());
}

z3::expr makeDummySortConst(z3::context &ctx, const z3::sort &sort) {
  static uint64_t id = 0;

  std::string name("__MM_Dummy_Slot_Variable_");
  name = name + std::to_string(id++);

  return ctx.constant(name.c_str(), sort);
}
} // namespace

namespace symabs_ai {
unique_ptr<MemoryModel> MemoryModel::New(const FunctionContext &fctx) {
  auto variant =
      fctx.getConfig().get<std::string>("MemoryModel", "Variant", "NoMemory");
  int addr_bits = fctx.getConfig().get<int>("MemoryModel", "AddressBits", -1);

  if (variant == "NoMemory") {
    return std::make_unique<memory::NoMemory>(fctx);
  } else if (variant == "LittleEndian") {
    return std::make_unique<memory::LittleEndian>(fctx, addr_bits);
  } else if (variant == "Aligned") {
    return std::make_unique<memory::Aligned>(fctx);
  } else if (variant == "BlockModel") {
    return std::make_unique<memory::BlockModel>(fctx);
  } else if (variant == "RegionModel") {
    return std::make_unique<memory::RegionModel>(fctx);
  }

  llvm_unreachable("unknown memory model");
}

z3::sort MemoryModel::ptr_sort() const { return PtrSort_; }

z3::expr MemoryModel::allocate(z3::expr, z3::expr, z3::expr, z3::expr) const {
  return Fctx_.getZ3().bool_val(true);
}

z3::expr MemoryModel::deallocate(z3::expr, z3::expr, z3::expr) const {
  return Fctx_.getZ3().bool_val(true);
}

z3::expr MemoryModel::getelementptr(z3::expr result, z3::expr ptr,
                                    z3::expr offset) const {
  return result == ptr + offset;
}

z3::expr MemoryModel::ptrtoint(z3::expr result, z3::expr arg,
                               unsigned int size) const {
  return result == adjustBitwidth(arg, size);
}

z3::expr MemoryModel::inttoptr(z3::expr result, z3::expr arg) const {
  unsigned int size = Fctx_.getPointerSize();
  return result == adjustBitwidth(arg, size);
}

z3::expr MemoryModel::make_nullptr() const {
  return Fctx_.getZ3().bv_val(0, Fctx_.getPointerSize());
}

z3::expr MemoryModel::init_memory(z3::expr) const {
  return Fctx_.getZ3().bool_val(true);
}

z3::expr MemoryModel::loadInst(z3::expr result, z3::expr mem, z3::expr addr,
                               const llvm::LoadInst &) const {
  return load(result, mem, addr);
}

z3::expr MemoryModel::storeInst(z3::expr pre, z3::expr post, z3::expr addr,
                                const z3::expr *val,
                                const llvm::StoreInst &SI) const {
  if (!SI.isVolatile() && val != nullptr)
    return store(pre, post, addr, *val);
  return Fctx_.getZ3().bool_val(true);
}

z3::expr MemoryModel::allocaInst(z3::expr pre, z3::expr post,
                                 const llvm::AllocaInst &, z3::expr result,
                                 z3::expr size) const {
  return allocate(pre, post, result, size);
}

z3::expr MemoryModel::atomicRmwInst(z3::expr, z3::expr,
                                    const llvm::AtomicRMWInst &) const {
  return Fctx_.getZ3().bool_val(true);
}

z3::expr
MemoryModel::atomicCmpXchgInst(z3::expr, z3::expr,
                               const llvm::AtomicCmpXchgInst &) const {
  return Fctx_.getZ3().bool_val(true);
}

z3::expr MemoryModel::callInst(z3::expr, z3::expr,
                               const llvm::CallBase &) const {
  return Fctx_.getZ3().bool_val(true);
}

namespace memory {
z3::expr RestrictedSpace::load(z3::expr result, z3::expr mem,
                               z3::expr addr) const {
  z3::expr small_addr = z3_ext::extract(AddrSort_.bv_size() - 1, 0, addr);
  return loadRestricted(result, mem, small_addr);
}

z3::expr RestrictedSpace::store(z3::expr pre, z3::expr post, z3::expr addr,
                                z3::expr val) const {
  z3::expr small_addr = z3_ext::extract(AddrSort_.bv_size() - 1, 0, addr);
  return storeRestricted(pre, post, small_addr, val);
}

z3::expr LittleEndian::loadRestricted(z3::expr result, z3::expr mem,
                                      z3::expr addr) const {
  unsigned bitwidth = result.get_sort().bv_size();
  assert(bitwidth % 8 == 0);
  unique_ptr<z3::expr> res_val;

  for (unsigned byte = 0; byte < bitwidth / 8; byte++) {
    z3::expr new_byte =
        select(mem, addr + Z3_.bv_val(byte, AddrSort_.bv_size()));

    if (res_val)
      res_val.reset(new z3::expr(z3_ext::concat(new_byte, *res_val)));
    else
      res_val.reset(new z3::expr(new_byte));
  }

  return result == *res_val;
}

z3::expr LittleEndian::storeRestricted(z3::expr pre, z3::expr post,
                                       z3::expr addr, z3::expr val) const {
  z3::expr formula = Z3_.bool_val(true);
  unsigned bitwidth = val.get_sort().bv_size();
  assert(bitwidth % 8 == 0);

  for (unsigned byte = 0; byte < bitwidth / 8; byte++) {
    z3::expr sub_val = extractByte(byte, val);
    z3::expr sub_addr = addr + Z3_.bv_val(byte, AddrSort_.bv_size());
    z3::expr post_expr = z3::store(pre, sub_addr, sub_val);
    formula = formula && (post == post_expr);
  }

  return formula;
}

z3::expr LittleEndian::copy(z3::expr mem_pre, z3::expr mem_post) const {
  return mem_pre == mem_post;
}

z3::expr Aligned::load(z3::expr result, z3::expr mem, z3::expr addr) const {
  if (result.get_sort().bv_size() != ValSort_.bv_size()) {
    // load of a different size; assume it can result in any value (but
    // still constrain the address to be aligned)
    z3::expr zero_bits = z3_ext::extract(AlignmentBits_ - 1, 0, addr);
    return zero_bits == Z3_.bv_val(0, AlignmentBits_);
  }

  z3::expr idx =
      z3_ext::extract(addr.get_sort().bv_size() - 1, AlignmentBits_, addr);
  z3::expr zero_bits = z3_ext::extract(AlignmentBits_ - 1, 0, addr);

  return result == z3::select(mem, idx) &&
         zero_bits == Z3_.bv_val(0, AlignmentBits_);
}

z3::expr Aligned::store(z3::expr pre, z3::expr post, z3::expr addr,
                        z3::expr val) const {
  if (val.get_sort().bv_size() != ValSort_.bv_size()) {
    // assume anything can happen
    // TODO: in some cases the rest of the memory can be preserved
    z3::expr zero_bits = z3_ext::extract(AlignmentBits_ - 1, 0, addr);
    return zero_bits == Z3_.bv_val(0, AlignmentBits_);
  }

  z3::expr idx =
      z3_ext::extract(addr.get_sort().bv_size() - 1, AlignmentBits_, addr);
  z3::expr zero_bits = z3_ext::extract(AlignmentBits_ - 1, 0, addr);

  return post == z3::store(pre, idx, val) &&
         zero_bits == Z3_.bv_val(0, AlignmentBits_);
}

z3::expr Aligned::copy(z3::expr mem_pre, z3::expr mem_post) const {
  return mem_pre == mem_post;
}

BlockModel::BlockModel(const FunctionContext &fctx)
    : MemoryModel(fctx), Sort_(fctx.getZ3()), MkMem_(fctx.getZ3()),
      GetNextAlloc_(fctx.getZ3()), GetMap_(fctx.getZ3()),
      PtrSort_(fctx.getZ3()), BlockIdSort_(fctx.getZ3().int_sort()),
      MkPtr_(fctx.getZ3()), GetIdx_(fctx.getZ3()), GetBlock_(fctx.getZ3()),
      BaseAddr_(fctx.getZ3().function(
          "__mm_base_addr", BlockIdSort_,
          fctx.getZ3().bv_sort(fctx.getPointerSize()))),
      IntToPtrBlk_(fctx.getZ3().function(
          "__mm_inttoptr_blk",
          fctx.getZ3().bv_sort(fctx.getPointerSize()), BlockIdSort_)) {
  auto &ctx = Fctx_.getZ3();
  unsigned bits = Fctx_.getPointerSize();

  makePairSort(ctx, PtrSort_, GetIdx_, GetBlock_, MkPtr_, "get_idx",
               Fctx_.getZ3().bv_sort(bits), "get_block", BlockIdSort_, "ptr");

  makePairSort(ctx, Sort_, GetNextAlloc_, GetMap_, MkMem_, "get_next_alloc",
               BlockIdSort_, "get_map",
               ctx.array_sort(BlockIdSort_, ctx.bv_sort(bits)), "mem");
}

z3::expr BlockModel::copy(z3::expr mem_before, z3::expr mem_after) const {
  return mem_before == mem_after;
}

z3::sort BlockModel::sort() const { return Sort_; }

z3::sort BlockModel::ptr_sort() const { return PtrSort_; }

z3::expr BlockModel::allocate(z3::expr mem_before, z3::expr mem_after,
                              z3::expr result, z3::expr size) const {
  unsigned int bits = Fctx_.getPointerSize();
  assert(size.is_bv() && size.get_sort().bv_size() == bits);
  z3::expr idx = Fctx_.getZ3().bv_val(0, bits);

  z3::expr next_alloc = nextAllocOf(mem_before);
  z3::expr next_alloc_new = next_alloc + 1;
  z3::expr map_new = z3::store(sizeMapOf(mem_before), next_alloc, size);
  z3::expr allocate_block = mem_after == MkMem_(next_alloc_new, map_new);

  return (result == MkPtr_(idx, next_alloc)) && allocate_block;
}

z3::expr BlockModel::deallocate(z3::expr mem_before, z3::expr mem_after,
                                z3::expr ptr) const {
  unsigned int bits = Fctx_.getPointerSize();
  z3::expr block = GetBlock_(ptr);
  z3::expr zero = Fctx_.getZ3().bv_val(0, bits);

  z3::expr next_alloc = nextAllocOf(mem_before);
  z3::expr map_new = z3::store(sizeMapOf(mem_before), block, zero);

  return mem_after == MkMem_(next_alloc, map_new);
}

z3::expr BlockModel::getelementptr(z3::expr result, z3::expr ptr,
                                   z3::expr offset) const {
  z3::expr val = GetIdx_(ptr) + offset;
  return result == MkPtr_(val, GetBlock_(ptr));
}

z3::expr BlockModel::ptrtoint(z3::expr result, z3::expr arg,
                              unsigned int size) const {
  z3::context &ctx = Fctx_.getZ3();
  if (!result.is_bv())
    return ctx.bool_val(true);
  const unsigned ptrBits = static_cast<unsigned>(Fctx_.getPointerSize());
  z3::expr bvZero = ctx.bv_val(0, ptrBits);
  z3::expr intZero = ctx.int_val(0);
  z3::expr blk = GetBlock_(arg);
  z3::expr addr = BaseAddr_(blk) + GetIdx_(arg);
  return (BaseAddr_(intZero) == bvZero) &&
         implies(blk > intZero, BaseAddr_(blk) != bvZero) &&
         (result == adjustBitwidth(addr, size));
}

z3::expr BlockModel::inttoptr(z3::expr result, z3::expr arg) const {
  z3::context &ctx = Fctx_.getZ3();
  if (!arg.is_bv())
    return ctx.bool_val(true);
  const unsigned ptrBits = static_cast<unsigned>(Fctx_.getPointerSize());
  z3::expr bvZero = ctx.bv_val(0, ptrBits);
  z3::expr intZero = ctx.int_val(0);
  z3::expr adj = adjustBitwidth(arg, ptrBits);
  z3::expr blk = IntToPtrBlk_(adj);
  z3::expr idx = adj - BaseAddr_(blk);
  return (BaseAddr_(intZero) == bvZero) &&
         (IntToPtrBlk_(bvZero) == intZero) &&
         ((adj == bvZero) == (blk == intZero)) &&
         (result == MkPtr_(idx, blk));
}

z3::expr BlockModel::make_nullptr() const {
  z3::expr idx = Fctx_.getZ3().bv_val(0, Fctx_.getPointerSize());
  z3::expr block = Fctx_.getZ3().int_val(0);
  return MkPtr_(idx, block);
}

z3::expr BlockModel::get_ptr_value(z3::expr x) const {
  // Derive the unconstrained BV symbol deterministically from the Z3 AST id
  // rather than a monotonically increasing counter, avoiding unbounded symbol
  // leaks into z3::context across solver iterations.
  const unsigned astId = Z3_get_ast_id(Fctx_.getZ3(), x);
  const std::string name = "__MM_Dummy_BV_Variable_" + std::to_string(astId);
  return Fctx_.getZ3().bv_const(name.c_str(), Fctx_.getPointerSize());
}

z3::expr BlockModel::no_alias(z3::expr p, z3::expr q) const {
  return GetBlock_(p) != GetBlock_(q);
}

z3::expr BlockModel::region_size(z3::expr mem, z3::expr p) const {
  z3::expr idx = GetIdx_(p);
  z3::expr block = GetBlock_(p);
  z3::expr bound = select(sizeMapOf(mem), block);
  return bound - idx;
}

z3::expr BlockModel::valid_region(z3::expr mem, z3::expr p) const {
  z3::expr idx = GetIdx_(p);
  z3::expr block = GetBlock_(p);
  z3::expr bound = select(sizeMapOf(mem), block);

  return z3::ult(idx, bound) && (block < nextAllocOf(mem));
}

z3::expr BlockModel::is_null_block(z3::expr p) const {
  return GetBlock_(p) == Fctx_.getZ3().int_val(0);
}

z3::expr BlockModel::init_memory(z3::expr mm) const {
  z3::expr int_zero = Fctx_.getZ3().int_val(0);
  z3::expr bv_zero = Fctx_.getZ3().bv_val(0, Fctx_.getPointerSize());

  // use only positive indices in the Map for new allocations
  z3::expr pos_alloc = nextAllocOf(mm) > int_zero;

  // define the 0-th entry of the Map to be a null region with null base address
  z3::expr null_block = (z3::select(sizeMapOf(mm), int_zero) == bv_zero) &&
                        (BaseAddr_(int_zero) == bv_zero) &&
                        (IntToPtrBlk_(bv_zero) == int_zero);

  return null_block && pos_alloc;
}

RegionModel::RegionModel(const FunctionContext &fctx)
    : BlockModel(fctx), RMemSort_(fctx.getZ3()), MkRMem_(fctx.getZ3()),
      RGetNextAlloc_(fctx.getZ3()), RGetMap_(fctx.getZ3()),
      RGetIntSlots_(fctx.getZ3()), RGetPtrSlots_(fctx.getZ3()) {
  auto &ctx = Fctx_.getZ3();
  unsigned bits = Fctx_.getPointerSize();
  makeTuple4Sort(ctx, RMemSort_, RGetNextAlloc_, RGetMap_, RGetIntSlots_,
                 RGetPtrSlots_, MkRMem_, "r_next_alloc", BlockIdSort_,
                 "r_map", ctx.array_sort(BlockIdSort_, ctx.bv_sort(bits)),
                 "r_int_slots", ctx.array_sort(BlockIdSort_, ctx.bv_sort(64)),
                 "r_ptr_slots", ctx.array_sort(BlockIdSort_, ptr_sort()),
                 "rmem");
}

z3::expr RegionModel::slotIntExpr(z3::expr mem, uint32_t slotId,
                                  unsigned bits) const {
  z3::context &ctx = Fctx_.getZ3();
  z3::expr raw = z3::select(RGetIntSlots_(mem), ctx.int_val(slotId));
  return adjustBitwidth(raw, bits);
}

z3::expr RegionModel::slotPtrExpr(z3::expr mem, uint32_t slotId) const {
  z3::context &ctx = Fctx_.getZ3();
  return z3::select(RGetPtrSlots_(mem), ctx.int_val(slotId));
}

z3::expr RegionModel::allocate(z3::expr mem_before, z3::expr mem_after,
                               z3::expr result, z3::expr size) const {
  unsigned int bits = Fctx_.getPointerSize();
  assert(size.is_bv() && size.get_sort().bv_size() == bits);
  z3::expr idx = Fctx_.getZ3().bv_val(0, bits);

  z3::expr next_alloc = nextAllocOf(mem_before);
  z3::expr next_alloc_new = next_alloc + 1;
  z3::expr map_new = z3::store(sizeMapOf(mem_before), next_alloc, size);
  z3::expr mem_new =
      MkRMem_(next_alloc_new, map_new, RGetIntSlots_(mem_before),
              RGetPtrSlots_(mem_before));

  return (result == MkPtr_(idx, next_alloc)) && (mem_after == mem_new);
}

z3::expr RegionModel::deallocate(z3::expr mem_before, z3::expr mem_after,
                                 z3::expr ptr) const {
  unsigned int bits = Fctx_.getPointerSize();
  z3::expr block = GetBlock_(ptr);
  z3::expr zero = Fctx_.getZ3().bv_val(0, bits);

  z3::expr map_new = z3::store(sizeMapOf(mem_before), block, zero);
  z3::expr mem_new = MkRMem_(nextAllocOf(mem_before), map_new,
                             RGetIntSlots_(mem_before),
                             RGetPtrSlots_(mem_before));

  return mem_after == mem_new;
}

z3::expr RegionModel::init_memory(z3::expr mm) const {
  z3::context &ctx = Fctx_.getZ3();
  z3::expr res = BlockModel::init_memory(mm);
  const HeapRegionOracle *oracle =
      Fctx_.getModuleContext().getHeapRegionOracle();
  if (!oracle)
    return res;

  for (const RegionSlotInfo &slot : Fctx_.regionSlots()) {
    auto init = oracle->lookupGlobalInitForRegion(
        slot.key, /*atProgramEntry=*/false, slot.valueType);
    if (!init.has_value())
      continue;
    if (!slot.isPointer && init->kind == ConstantScalarInit::Kind::Integer &&
        slot.intBits >= 1 && slot.intBits <= 64) {
      res = res && (slotIntExpr(mm, slot.slotId, slot.intBits) ==
                    ctx.bv_val(init->intVal.getZExtValue(), slot.intBits));
    } else if (slot.isPointer) {
      if (init->kind == ConstantScalarInit::Kind::NullPointer) {
        res = res && (slotPtrExpr(mm, slot.slotId) == make_nullptr());
      } else if (init->kind == ConstantScalarInit::Kind::Pointer) {
        res = res && !is_null_block(slotPtrExpr(mm, slot.slotId));
      }
    }
  }
  return res;
}

z3::expr RegionModel::entryInitMemory(z3::expr mm) const {
  z3::context &ctx = Fctx_.getZ3();
  z3::expr res = ctx.bool_val(true);
  const HeapRegionOracle *oracle =
      Fctx_.getModuleContext().getHeapRegionOracle();
  if (!oracle)
    return res;

  for (const RegionSlotInfo &slot : Fctx_.regionSlots()) {
    auto init = oracle->lookupGlobalInitForRegion(
        slot.key, /*atProgramEntry=*/true, slot.valueType);
    if (!init.has_value())
      continue;
    if (!slot.isPointer && init->kind == ConstantScalarInit::Kind::Integer &&
        slot.intBits >= 1 && slot.intBits <= 64) {
      res = res && (slotIntExpr(mm, slot.slotId, slot.intBits) ==
                    ctx.bv_val(init->intVal.getZExtValue(), slot.intBits));
    } else if (slot.isPointer) {
      if (init->kind == ConstantScalarInit::Kind::NullPointer) {
        res = res && (slotPtrExpr(mm, slot.slotId) == make_nullptr());
      } else if (init->kind == ConstantScalarInit::Kind::Pointer) {
        res = res && !is_null_block(slotPtrExpr(mm, slot.slotId));
      }
    }
  }
  return res;
}

z3::expr
RegionModel::havocMatchingSlots(z3::expr pre, z3::expr post, z3::expr nextAlloc,
                                z3::expr sizeMap,
                                const std::vector<RegionKey> &targets) const {
  z3::context &ctx = Fctx_.getZ3();
  z3::expr newInt = RGetIntSlots_(pre);
  z3::expr newPtr = RGetPtrSlots_(pre);

  for (const RegionSlotInfo &s : Fctx_.regionSlots()) {
    bool matches = false;
    for (const RegionKey &tk : targets) {
      if (s.key.overlaps(tk)) {
        matches = true;
        break;
      }
    }
    if (!matches)
      continue;
    z3::expr keyExpr = ctx.int_val(s.slotId);
    if (s.isPointer) {
      newPtr = z3::store(newPtr, keyExpr, makeDummySortConst(ctx, ptr_sort()));
    } else {
      newInt = z3::store(newInt, keyExpr, makeDummyBVConst(ctx, 64));
    }
  }
  return post == MkRMem_(nextAlloc, sizeMap, newInt, newPtr);
}

z3::expr RegionModel::preserveConfinedOnUnknown(z3::expr pre, z3::expr post,
                                                bool preserveBlockMap,
                                                bool useStrictlyLocalOnly) const {
  z3::context &ctx = Fctx_.getZ3();
  const HeapRegionOracle *oracle =
      Fctx_.getModuleContext().getHeapRegionOracle();
  const llvm::Function *F = Fctx_.getFunction();
  z3::expr cond = ctx.bool_val(true);
  if (preserveBlockMap) {
    cond = (nextAllocOf(post) == nextAllocOf(pre)) &&
           (sizeMapOf(post) == sizeMapOf(pre));
  }
  if (!oracle || !F)
    return cond;

  for (const RegionSlotInfo &s : Fctx_.regionSlots()) {
    const bool keep = useStrictlyLocalOnly
                          ? oracle->isStrictlyLocalTo(s.key.regionId, *F)
                          : oracle->isStackConfinedTo(s.key.regionId, *F);
    if (!keep)
      continue;
    z3::expr keyExpr = ctx.int_val(s.slotId);
    if (s.isPointer) {
      cond = cond &&
             (z3::select(RGetPtrSlots_(post), keyExpr) ==
              z3::select(RGetPtrSlots_(pre), keyExpr));
    } else {
      cond = cond &&
             (z3::select(RGetIntSlots_(post), keyExpr) ==
              z3::select(RGetIntSlots_(pre), keyExpr));
    }
  }
  return cond;
}

z3::expr RegionModel::loadInst(z3::expr result, z3::expr mem, z3::expr,
                               const llvm::LoadInst &LI) const {
  z3::context &ctx = Fctx_.getZ3();
  if (LI.isVolatile())
    return ctx.bool_val(true);
  const HeapRegionOracle *oracle =
      Fctx_.getModuleContext().getHeapRegionOracle();
  const llvm::Function *F = Fctx_.getFunction();
  llvm::DataLayout *dl = Fctx_.getModuleContext().getDataLayout();
  llvm::Type *valTy = LI.getType();
  if (!oracle || !F || !dl || !valTy || !valTy->isSized())
    return ctx.bool_val(true);

  const llvm::TypeSize ts = dl->getTypeStoreSize(valTy);
  if (ts.isScalable() || ts.getFixedSize() == 0)
    return ctx.bool_val(true);

  ResolvedAccess ra = oracle->resolveAccess(
      *F, &LI, LI.getPointerOperand(), ts.getFixedSize(), valTy);
  if (ra.canStrongUpdate()) {
    if (auto init = oracle->lookupGlobalInitForRegion(
            ra.targets.front(), /*atProgramEntry=*/false, valTy)) {
      if (!valTy->isPointerTy() &&
          init->kind == ConstantScalarInit::Kind::Integer && result.is_bv()) {
        return result == ctx.bv_val(init->intVal.getZExtValue(),
                                    result.get_sort().bv_size());
      }
      if (valTy->isPointerTy() && z3::eq(result.get_sort(), ptr_sort())) {
        if (init->kind == ConstantScalarInit::Kind::NullPointer)
          return result == make_nullptr();
        if (init->kind == ConstantScalarInit::Kind::Pointer)
          return !is_null_block(result);
      }
    }

    if (const RegionSlotInfo *slot = Fctx_.findRegionSlot(ra.targets.front())) {
      if (!slot->isPointer && valTy->isIntegerTy() &&
          valTy->getIntegerBitWidth() == slot->intBits && result.is_bv() &&
          result.get_sort().bv_size() == slot->intBits) {
        return result == slotIntExpr(mem, slot->slotId, slot->intBits);
      }
      if (slot->isPointer && valTy->isPointerTy() &&
          z3::eq(result.get_sort(), ptr_sort())) {
        return result == slotPtrExpr(mem, slot->slotId);
      }
    }
    return ctx.bool_val(true);
  }

  if (ra.kind == AccessResolutionKind::ExactTargets && !ra.targets.empty() &&
      ra.targets.size() <= 4) {
    z3::expr disj = ctx.bool_val(false);
    for (const RegionKey &tk : ra.targets) {
      if (!tk.isSingletonScalar())
        return ctx.bool_val(true);
      const RegionSlotInfo *slot = Fctx_.findRegionSlot(tk);
      if (!slot)
        return ctx.bool_val(true);
      if (!slot->isPointer && valTy->isIntegerTy() &&
          valTy->getIntegerBitWidth() == slot->intBits && result.is_bv() &&
          result.get_sort().bv_size() == slot->intBits) {
        disj = disj || (result == slotIntExpr(mem, slot->slotId, slot->intBits));
      } else if (slot->isPointer && valTy->isPointerTy() &&
                 z3::eq(result.get_sort(), ptr_sort())) {
        disj = disj || (result == slotPtrExpr(mem, slot->slotId));
      } else {
        return ctx.bool_val(true);
      }
    }
    return disj;
  }

  return ctx.bool_val(true);
}

z3::expr RegionModel::storeInst(z3::expr pre, z3::expr post, z3::expr,
                                const z3::expr *val,
                                const llvm::StoreInst &SI) const {
  z3::context &ctx = Fctx_.getZ3();
  const HeapRegionOracle *oracle =
      Fctx_.getModuleContext().getHeapRegionOracle();
  const llvm::Function *F = Fctx_.getFunction();
  llvm::DataLayout *dl = Fctx_.getModuleContext().getDataLayout();
  llvm::Type *valTy = SI.getValueOperand()->getType();
  if (!oracle || !F || !dl || !valTy || !valTy->isSized()) {
    return preserveConfinedOnUnknown(pre, post, /*preserveBlockMap=*/true,
                                     /*useStrictlyLocalOnly=*/true);
  }

  const llvm::TypeSize ts = dl->getTypeStoreSize(valTy);
  if (ts.isScalable() || ts.getFixedSize() == 0) {
    return preserveConfinedOnUnknown(pre, post, /*preserveBlockMap=*/true,
                                     /*useStrictlyLocalOnly=*/true);
  }

  ResolvedAccess ra = oracle->resolveAccess(
      *F, &SI, SI.getPointerOperand(), ts.getFixedSize(), valTy);
  if (!SI.isVolatile() && val != nullptr && ra.canStrongUpdate()) {
    const RegionKey &target = ra.targets.front();
    const RegionSlotInfo *slot = Fctx_.findRegionSlot(target);
    z3::expr newInt = RGetIntSlots_(pre);
    z3::expr newPtr = RGetPtrSlots_(pre);

    bool wroteTarget = false;
    if (slot) {
      z3::expr keyExpr = ctx.int_val(slot->slotId);
      if (!slot->isPointer && val->is_bv() &&
          val->get_sort().bv_size() == slot->intBits && slot->intBits <= 64) {
        newInt = z3::store(newInt, keyExpr, adjustBitwidth(*val, 64));
        wroteTarget = true;
      } else if (slot->isPointer && z3::eq(val->get_sort(), ptr_sort())) {
        newPtr = z3::store(newPtr, keyExpr, *val);
        wroteTarget = true;
      }
    }

    for (const RegionSlotInfo &s : Fctx_.regionSlots()) {
      if (wroteTarget && s.key == target)
        continue;
      if (!s.key.overlaps(target))
        continue;
      z3::expr keyExpr = ctx.int_val(s.slotId);
      if (s.isPointer) {
        newPtr = z3::store(newPtr, keyExpr, makeDummySortConst(ctx, ptr_sort()));
      } else {
        newInt = z3::store(newInt, keyExpr, makeDummyBVConst(ctx, 64));
      }
    }
    return post ==
           MkRMem_(nextAllocOf(pre), sizeMapOf(pre), newInt, newPtr);
  }

  if (ra.kind == AccessResolutionKind::ExactTargets) {
    return havocMatchingSlots(pre, post, nextAllocOf(pre), sizeMapOf(pre),
                              ra.targets);
  }

  return preserveConfinedOnUnknown(pre, post, /*preserveBlockMap=*/true,
                                   /*useStrictlyLocalOnly=*/true);
}

z3::expr RegionModel::allocaInst(z3::expr pre, z3::expr post,
                                 const llvm::AllocaInst &AI, z3::expr result,
                                 z3::expr size) const {
  z3::context &ctx = Fctx_.getZ3();
  unsigned int bits = Fctx_.getPointerSize();
  assert(size.is_bv() && size.get_sort().bv_size() == bits);
  z3::expr idx = ctx.bv_val(0, bits);

  z3::expr next_alloc = nextAllocOf(pre);
  z3::expr next_alloc_new = next_alloc + 1;
  z3::expr map_new = z3::store(sizeMapOf(pre), next_alloc, size);

  z3::expr newInt = RGetIntSlots_(pre);
  z3::expr newPtr = RGetPtrSlots_(pre);
  if (const HeapRegionOracle *oracle =
          Fctx_.getModuleContext().getHeapRegionOracle()) {
    for (const RegionSlotInfo &s : Fctx_.regionSlots()) {
      const RegionMeta *meta = oracle->getRegionMeta(s.key.regionId);
      if (!meta || meta->canonicalAlloc != &AI)
        continue;
      z3::expr keyExpr = ctx.int_val(s.slotId);
      if (s.isPointer) {
        newPtr = z3::store(newPtr, keyExpr, makeDummySortConst(ctx, ptr_sort()));
      } else {
        newInt = z3::store(newInt, keyExpr, makeDummyBVConst(ctx, 64));
      }
    }
  }

  z3::expr mem_new = MkRMem_(next_alloc_new, map_new, newInt, newPtr);
  return (result == MkPtr_(idx, next_alloc)) && (post == mem_new);
}

z3::expr RegionModel::atomicRmwInst(z3::expr pre, z3::expr post,
                                    const llvm::AtomicRMWInst &RMW) const {
  const HeapRegionOracle *oracle =
      Fctx_.getModuleContext().getHeapRegionOracle();
  const llvm::Function *F = Fctx_.getFunction();
  llvm::DataLayout *dl = Fctx_.getModuleContext().getDataLayout();
  llvm::Type *valTy = RMW.getValOperand()->getType();
  if (!oracle || !F || !dl || !valTy || !valTy->isSized()) {
    return preserveConfinedOnUnknown(pre, post, /*preserveBlockMap=*/true,
                                     /*useStrictlyLocalOnly=*/true);
  }
  const llvm::TypeSize ts = dl->getTypeStoreSize(valTy);
  if (ts.isScalable() || ts.getFixedSize() == 0) {
    return preserveConfinedOnUnknown(pre, post, /*preserveBlockMap=*/true,
                                     /*useStrictlyLocalOnly=*/true);
  }
  ResolvedAccess ra = oracle->resolveAccess(
      *F, &RMW, RMW.getPointerOperand(), ts.getFixedSize(), valTy);
  if (ra.kind == AccessResolutionKind::ExactTargets) {
    return havocMatchingSlots(pre, post, nextAllocOf(pre), sizeMapOf(pre),
                              ra.targets);
  }
  return preserveConfinedOnUnknown(pre, post, /*preserveBlockMap=*/true,
                                   /*useStrictlyLocalOnly=*/true);
}

z3::expr
RegionModel::atomicCmpXchgInst(z3::expr pre, z3::expr post,
                               const llvm::AtomicCmpXchgInst &CX) const {
  const HeapRegionOracle *oracle =
      Fctx_.getModuleContext().getHeapRegionOracle();
  const llvm::Function *F = Fctx_.getFunction();
  llvm::DataLayout *dl = Fctx_.getModuleContext().getDataLayout();
  llvm::Type *valTy = CX.getNewValOperand()->getType();
  if (!oracle || !F || !dl || !valTy || !valTy->isSized()) {
    return preserveConfinedOnUnknown(pre, post, /*preserveBlockMap=*/true,
                                     /*useStrictlyLocalOnly=*/true);
  }
  const llvm::TypeSize ts = dl->getTypeStoreSize(valTy);
  if (ts.isScalable() || ts.getFixedSize() == 0) {
    return preserveConfinedOnUnknown(pre, post, /*preserveBlockMap=*/true,
                                     /*useStrictlyLocalOnly=*/true);
  }
  ResolvedAccess ra = oracle->resolveAccess(
      *F, &CX, CX.getPointerOperand(), ts.getFixedSize(), valTy);
  if (ra.kind == AccessResolutionKind::ExactTargets) {
    return havocMatchingSlots(pre, post, nextAllocOf(pre), sizeMapOf(pre),
                              ra.targets);
  }
  return preserveConfinedOnUnknown(pre, post, /*preserveBlockMap=*/true,
                                   /*useStrictlyLocalOnly=*/true);
}

z3::expr RegionModel::callInst(z3::expr pre, z3::expr post,
                               const llvm::CallBase &CB) const {
  const HeapRegionOracle *oracle =
      Fctx_.getModuleContext().getHeapRegionOracle();
  if (!oracle)
    return Fctx_.getZ3().bool_val(true);

  const CallModRefEffect eff = oracle->resolveModRef(CB);
  if (!eff.modifiesUnknownMemory) {
    z3::context &ctx = Fctx_.getZ3();
    std::optional<uint32_t> zeroInitRegionId;
    if (eff.returnsZeroInitialized && CB.getType()->isPointerTy() &&
        Fctx_.getFunction()) {
      ResolvedAccess ra =
          oracle->resolveAccess(*Fctx_.getFunction(), &CB, &CB, 0, nullptr);
      if (ra.kind == AccessResolutionKind::ExactTargets &&
          ra.targets.size() == 1 && !ra.targets.front().isSummary)
        zeroInitRegionId = ra.targets.front().regionId;
    }
    if (eff.modifiedRegions.empty() && !zeroInitRegionId.has_value())
      return post == pre;

    z3::expr newInt = RGetIntSlots_(pre);
    z3::expr newPtr = RGetPtrSlots_(pre);
    bool touched = false;
    for (const RegionSlotInfo &s : Fctx_.regionSlots()) {
      if (zeroInitRegionId && s.key.regionId == *zeroInitRegionId) {
        z3::expr keyExpr = ctx.int_val(s.slotId);
        if (s.isPointer)
          newPtr = z3::store(newPtr, keyExpr, make_nullptr());
        else
          newInt = z3::store(newInt, keyExpr, ctx.bv_val(0, 64));
        touched = true;
        continue;
      }
      bool matches = false;
      for (const RegionKey &tk : eff.modifiedRegions) {
        if (s.key.overlaps(tk)) {
          matches = true;
          break;
        }
      }
      if (!matches)
        continue;
      z3::expr keyExpr = ctx.int_val(s.slotId);
      if (s.isPointer)
        newPtr = z3::store(newPtr, keyExpr, makeDummySortConst(ctx, ptr_sort()));
      else
        newInt = z3::store(newInt, keyExpr, makeDummyBVConst(ctx, 64));
      touched = true;
    }
    if (!touched)
      return post == pre;
    return post ==
           MkRMem_(nextAllocOf(pre), sizeMapOf(pre), newInt, newPtr);
  }

  return preserveConfinedOnUnknown(pre, post, /*preserveBlockMap=*/false,
                                   /*useStrictlyLocalOnly=*/true);
}

} // namespace memory
} // namespace symabs_ai
