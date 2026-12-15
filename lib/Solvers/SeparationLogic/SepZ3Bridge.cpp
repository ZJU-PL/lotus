#include "Solvers/SeparationLogic/SepZ3Bridge.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lotus::sep {

namespace {

unsigned z3AstId(z3::context &ctx, Z3_ast ast) {
  return Z3_get_ast_id(ctx, ast);
}

unsigned z3SortId(z3::context &ctx, const z3::sort &s) {
  return Z3_get_ast_id(ctx, Z3_sort_to_ast(ctx, s));
}

bool isArrayToBoolSort(z3::context &ctx, const z3::sort &s) {
  return s.sort_kind() == Z3_ARRAY_SORT &&
         Z3_get_sort_kind(ctx, Z3_get_array_sort_range(ctx, s)) == Z3_BOOL_SORT;
}

std::string bvTermDecimal(const Term &t) { return t.getBitVectorValue(10); }

std::string normalizeZ3RealString(const std::string &raw) {
  std::string s = raw;
  if (s.rfind("(- ", 0) == 0 && s.back() == ')')
    s = "-" + s.substr(3, s.size() - 4);
  if (s.rfind("(/ ", 0) == 0 && s.back() == ')') {
    std::string inner = s.substr(3, s.size() - 4);
    auto sp = inner.find(' ');
    if (sp != std::string::npos)
      s = inner.substr(0, sp) + "/" + inner.substr(sp + 1);
  }
  return s;
}

std::string normalizeZ3IntString(const std::string &raw) {
  if (raw.rfind("(- ", 0) == 0 && raw.back() == ')')
    return "-" + raw.substr(3, raw.size() - 4);
  return raw;
}

} // namespace

// ---------------------------------------------------------------------------
// Z3Bridge::Impl
// ---------------------------------------------------------------------------

struct Z3Bridge::Impl {
  TermManager &tm;
  z3::context &ctx;
  Z3BridgeOptions opts;

  struct DtInfo {
    z3::sort sort;
    std::unordered_map<std::string, z3::func_decl> constructors;
    std::unordered_map<std::string, z3::func_decl> testers;
    std::unordered_map<std::string, z3::func_decl> selectors;
    std::vector<std::string> ctorOrder;
    std::unordered_map<std::string, std::vector<std::string>> ctorSelectors;
  };

  uint64_t nextTempId = 0;

  // sep -> Z3 caches
  std::unordered_map<uint64_t, z3::sort> sortCache;
  std::unordered_map<uint64_t, DtInfo> dtCache;
  std::unordered_map<uint64_t, z3::expr> constCache;
  std::unordered_map<uint64_t, z3::func_decl> funcCache;
  std::unordered_map<std::string, uint64_t> usedConstNames;
  std::unordered_map<std::string, uint64_t> usedFuncNames;
  std::unordered_map<std::string, Term> uninterpValCache;

  // Z3 -> sep caches
  std::unordered_map<unsigned, Sort> z3ArrSortCache;
  std::unordered_map<unsigned, Sort> z3SetSortCache;
  std::unordered_map<unsigned, std::string> recognizerToCtorName;
  std::unordered_map<unsigned, Term> z3FuncCache;
  std::unordered_map<unsigned, Term> z3ConstAsArrayCache;
  std::unordered_map<unsigned, Term> z3ConstAsSetCache;
  std::unordered_map<unsigned, Term> z3ClosedAstAsArrayCache;
  std::unordered_map<unsigned, Term> z3ClosedAstAsSetCache;
  std::unordered_set<unsigned> setAstIds;

  Impl(TermManager &tm_, z3::context &ctx_, Z3BridgeOptions opts_)
      : tm(tm_), ctx(ctx_), opts(std::move(opts_)) {}

  void clear() {
    nextTempId = 0;
    sortCache.clear();
    dtCache.clear();
    constCache.clear();
    funcCache.clear();
    usedConstNames.clear();
    usedFuncNames.clear();
    uninterpValCache.clear();
    z3ArrSortCache.clear();
    z3SetSortCache.clear();
    recognizerToCtorName.clear();
    z3FuncCache.clear();
    z3ConstAsArrayCache.clear();
    z3ConstAsSetCache.clear();
    z3ClosedAstAsArrayCache.clear();
    z3ClosedAstAsSetCache.clear();
    setAstIds.clear();
  }

  // ---- Z3 set-context pre-scan -------------------------------------------

  void collectSetContext(const z3::expr &root) {
    // Collect all nodes used inside Z3_OP_SET_* and propagate across = / ite / distinct.
    std::vector<z3::expr> allNodes;
    std::unordered_set<unsigned> seen;
    std::vector<z3::expr> stack{root};
    while (!stack.empty()) {
      z3::expr cur = stack.back();
      stack.pop_back();
      unsigned id = z3AstId(ctx, cur);
      if (!seen.insert(id).second)
        continue;
      allNodes.push_back(cur);
      if (cur.is_app()) {
        for (unsigned i = 0; i < cur.num_args(); ++i)
          stack.push_back(cur.arg(i));
      } else if (cur.is_quantifier()) {
        stack.push_back(z3::expr(ctx, Z3_get_quantifier_body(ctx, cur)));
      }
    }

    auto markSub = [&](const z3::expr &e) {
      if (isArrayToBoolSort(ctx, e.get_sort()))
        setAstIds.insert(z3AstId(ctx, e));
    };

    for (const auto &cur : allNodes) {
      if (!cur.is_app())
        continue;
      Z3_decl_kind dk = cur.decl().decl_kind();
      if (dk == Z3_OP_SET_UNION || dk == Z3_OP_SET_INTERSECT ||
          dk == Z3_OP_SET_DIFFERENCE || dk == Z3_OP_SET_COMPLEMENT) {
        markSub(cur);
        for (unsigned i = 0; i < cur.num_args(); ++i)
          markSub(cur.arg(i));
      } else if (dk == Z3_OP_SET_SUBSET) {
        for (unsigned i = 0; i < cur.num_args(); ++i)
          markSub(cur.arg(i));
      }
    }

    bool changed = true;
    while (changed) {
      changed = false;
      for (const auto &cur : allNodes) {
        if (!cur.is_app())
          continue;
        unsigned id = z3AstId(ctx, cur);
        Z3_decl_kind dk = cur.decl().decl_kind();
        auto propagate = [&](const z3::expr &a, const z3::expr &b) {
          unsigned ida = z3AstId(ctx, a);
          unsigned idb = z3AstId(ctx, b);
          if (setAstIds.count(ida) && !setAstIds.count(idb) &&
              isArrayToBoolSort(ctx, b.get_sort())) {
            setAstIds.insert(idb);
            changed = true;
          } else if (setAstIds.count(idb) && !setAstIds.count(ida) &&
                     isArrayToBoolSort(ctx, a.get_sort())) {
            setAstIds.insert(ida);
            changed = true;
          }
        };
        if (dk == Z3_OP_EQ || dk == Z3_OP_IFF) {
          if (cur.num_args() == 2)
            propagate(cur.arg(0), cur.arg(1));
        } else if (dk == Z3_OP_DISTINCT) {
          bool anySet = false;
          for (unsigned i = 0; i < cur.num_args(); ++i)
            anySet = anySet || setAstIds.count(z3AstId(ctx, cur.arg(i)));
          if (anySet) {
            for (unsigned i = 0; i < cur.num_args(); ++i) {
              if (!setAstIds.count(z3AstId(ctx, cur.arg(i))) &&
                  isArrayToBoolSort(ctx, cur.arg(i).get_sort())) {
                setAstIds.insert(z3AstId(ctx, cur.arg(i)));
                changed = true;
              }
            }
          }
        } else if (dk == Z3_OP_ITE && cur.num_args() == 3) {
          if (setAstIds.count(id)) {
            if (!setAstIds.count(z3AstId(ctx, cur.arg(1)))) {
              markSub(cur.arg(1));
              changed = true;
            }
            if (!setAstIds.count(z3AstId(ctx, cur.arg(2)))) {
              markSub(cur.arg(2));
              changed = true;
            }
          } else if (setAstIds.count(z3AstId(ctx, cur.arg(1))) ||
                     setAstIds.count(z3AstId(ctx, cur.arg(2)))) {
            if (isArrayToBoolSort(ctx, cur.get_sort())) {
              setAstIds.insert(id);
              markSub(cur.arg(1));
              markSub(cur.arg(2));
              changed = true;
            }
          }
        } else if (dk == Z3_OP_STORE && cur.num_args() == 3) {
          unsigned baseId = z3AstId(ctx, cur.arg(0));
          if (setAstIds.count(id) && !setAstIds.count(baseId)) {
            setAstIds.insert(baseId);
            changed = true;
          } else if (setAstIds.count(baseId) && !setAstIds.count(id)) {
            setAstIds.insert(id);
            changed = true;
          }
        } else if ((dk == Z3_OP_SET_UNION || dk == Z3_OP_SET_INTERSECT ||
                    dk == Z3_OP_SET_DIFFERENCE || dk == Z3_OP_SET_COMPLEMENT) &&
                   setAstIds.count(id)) {
          for (unsigned i = 0; i < cur.num_args(); ++i) {
            unsigned aid = z3AstId(ctx, cur.arg(i));
            if (!setAstIds.count(aid) &&
                isArrayToBoolSort(ctx, cur.arg(i).get_sort())) {
              setAstIds.insert(aid);
              changed = true;
            }
          }
        }
      }
    }
  }

  // ---- sep::Sort -> z3::sort ---------------------------------------------

  z3::sort toZ3Sort(const Sort &s) {
    if (s.isNull())
      throw SepException("Cannot translate null sort to Z3");
    uint64_t id = s.getId();
    auto it = sortCache.find(id);
    if (it != sortCache.end())
      return it->second;

    z3::sort zs(ctx);
    switch (s.getKind()) {
    case SortKind::BOOL:
      zs = ctx.bool_sort();
      break;
    case SortKind::INT:
      zs = ctx.int_sort();
      break;
    case SortKind::REAL:
      zs = ctx.real_sort();
      break;
    case SortKind::BITVECTOR:
      zs = ctx.bv_sort(s.getBitVectorSize());
      break;
    case SortKind::UNINTERPRETED: {
      std::string sname =
          opts.mangleSymbols ? (s.getName() + "__s" + std::to_string(id))
                             : s.getName();
      zs = ctx.uninterpreted_sort(sname.c_str());
      break;
    }
    case SortKind::ARRAY:
      zs = ctx.array_sort(toZ3Sort(s.getArrayIndexSort()),
                          toZ3Sort(s.getArrayElementSort()));
      break;
    case SortKind::SET:
      zs = z3::sort(ctx, Z3_mk_set_sort(ctx, toZ3Sort(s.getSetElementSort())));
      break;
    case SortKind::DATATYPE:
      return translateDatatypeGroupToZ3({s});
    case SortKind::FUNCTION:
      throw SepException(
          "Function sort cannot be translated directly as Z3 value sort");
    default:
      throw SepException("Unsupported sort kind");
    }
    sortCache.emplace(id, zs);
    return zs;
  }

  z3::sort translateDatatypeGroupToZ3(const std::vector<Sort> &sorts) {
    std::vector<Sort> group;
    std::unordered_set<uint64_t> groupIds;
    std::vector<Sort> work = sorts;
    while (!work.empty()) {
      Sort cur = work.back();
      work.pop_back();
      if (!cur.isDatatype() || !groupIds.insert(cur.getId()).second)
        continue;
      if (sortCache.count(cur.getId()))
        continue;
      group.push_back(cur);
      for (const auto &c : cur.getDatatypeDecl().constructors) {
        for (const auto &sel : c.selectors) {
          if (sel.sort.isDatatype() && !sortCache.count(sel.sort.getId()))
            work.push_back(sel.sort);
        }
      }
    }
    if (group.empty())
      return sortCache.at(sorts[0].getId());

    std::unordered_map<uint64_t, unsigned> idToIdx;
    for (unsigned i = 0; i < group.size(); ++i)
      idToIdx[group[i].getId()] = i;

    std::vector<Z3_symbol> dtNames(group.size());
    std::vector<std::vector<Z3_constructor>> ctorHandles(group.size());
    std::vector<Z3_constructor_list> ctorLists(group.size());

    for (unsigned i = 0; i < group.size(); ++i) {
      const auto &decl = group[i].getDatatypeDecl();
      std::string dtSym =
          opts.mangleSymbols
              ? (decl.name + "__dt" + std::to_string(group[i].getId()))
              : decl.name;
      dtNames[i] = Z3_mk_string_symbol(ctx, dtSym.c_str());

      for (const auto &c : decl.constructors) {
        unsigned nf = static_cast<unsigned>(c.selectors.size());
        std::vector<Z3_symbol> fNames(nf);
        std::vector<Z3_sort> fSorts(nf);
        std::vector<unsigned> fRefs(nf, 0);
        for (unsigned j = 0; j < nf; ++j) {
          const auto &sel = c.selectors[j];
          fNames[j] = Z3_mk_string_symbol(ctx, sel.name.c_str());
          auto idxIt = idToIdx.find(sel.sort.getId());
          if (idxIt != idToIdx.end()) {
            fSorts[j] = nullptr;
            fRefs[j] = idxIt->second;
          } else {
            fSorts[j] = toZ3Sort(sel.sort);
          }
        }
        std::string recName = "is-" + c.name;
        Z3_constructor zc = Z3_mk_constructor(
            ctx, Z3_mk_string_symbol(ctx, c.name.c_str()),
            Z3_mk_string_symbol(ctx, recName.c_str()), nf,
            nf ? fNames.data() : nullptr, nf ? fSorts.data() : nullptr,
            nf ? fRefs.data() : nullptr);
        ctorHandles[i].push_back(zc);
      }
      ctorLists[i] = Z3_mk_constructor_list(
          ctx, static_cast<unsigned>(ctorHandles[i].size()),
          ctorHandles[i].data());
    }

    std::vector<Z3_sort> outSorts(group.size());
    Z3_mk_datatypes(ctx, static_cast<unsigned>(group.size()), dtNames.data(),
                    outSorts.data(), ctorLists.data());

    for (unsigned i = 0; i < group.size(); ++i) {
      z3::sort zs(ctx, outSorts[i]);
      uint64_t sid = group[i].getId();
      sortCache.emplace(sid, zs);

      DtInfo info{zs, {}, {}, {}, {}, {}};
      const auto &decl = group[i].getDatatypeDecl();
      for (unsigned ci = 0; ci < decl.constructors.size(); ++ci) {
        const auto &c = decl.constructors[ci];
        unsigned nf = static_cast<unsigned>(c.selectors.size());
        Z3_func_decl zCtor = nullptr;
        Z3_func_decl zTest = nullptr;
        std::vector<Z3_func_decl> zAccs(nf);
        Z3_query_constructor(ctx, ctorHandles[i][ci], nf, &zCtor, &zTest,
                             nf ? zAccs.data() : nullptr);
        z3::func_decl ctorDecl(ctx, zCtor);
        z3::func_decl testDecl(ctx, zTest);
        info.constructors.emplace(c.name, ctorDecl);
        info.testers.emplace(c.name, testDecl);
        recognizerToCtorName[Z3_get_ast_id(
            ctx, Z3_func_decl_to_ast(ctx, testDecl))] = c.name;
        info.ctorOrder.push_back(c.name);
        std::vector<std::string> selNames;
        for (unsigned j = 0; j < nf; ++j) {
          info.selectors.emplace(c.selectors[j].name,
                                 z3::func_decl(ctx, zAccs[j]));
          selNames.push_back(c.selectors[j].name);
        }
        info.ctorSelectors.emplace(c.name, std::move(selNames));
      }
      dtCache.emplace(sid, std::move(info));
      z3ArrSortCache.emplace(z3SortId(ctx, zs), group[i]);
    }

    for (unsigned i = 0; i < group.size(); ++i) {
      Z3_del_constructor_list(ctx, ctorLists[i]);
      for (auto zc : ctorHandles[i])
        Z3_del_constructor(ctx, zc);
    }

    return sortCache.at(sorts[0].getId());
  }

  // ---- z3::sort -> sep::Sort ---------------------------------------------

  Sort toSepSort(const z3::sort &zs, bool asSetSort) {
    unsigned sid = z3SortId(ctx, zs);
    auto &cache = asSetSort ? z3SetSortCache : z3ArrSortCache;
    auto it = cache.find(sid);
    if (it != cache.end())
      return it->second;

    Sort res;
    switch (zs.sort_kind()) {
    case Z3_BOOL_SORT:
      res = tm.getBooleanSort();
      break;
    case Z3_INT_SORT:
      res = tm.getIntegerSort();
      break;
    case Z3_REAL_SORT:
      res = tm.getRealSort();
      break;
    case Z3_BV_SORT:
      res = tm.mkBitVectorSort(zs.bv_size());
      break;
    case Z3_UNINTERPRETED_SORT:
      res = tm.mkUninterpretedSort(zs.name().str());
      sortCache.emplace(res.getId(), zs);
      break;
    case Z3_ARRAY_SORT: {
      z3::sort dom = zs.array_domain();
      z3::sort rng = zs.array_range();
      if (asSetSort && rng.is_bool())
        res = tm.mkSetSort(toSepSort(dom, false));
      else
        res = tm.mkArraySort(toSepSort(dom, false), toSepSort(rng, false));
      sortCache.emplace(res.getId(), zs);
      break;
    }
    case Z3_DATATYPE_SORT:
      return translateZ3DatatypeGroupToSep(zs);
    default:
      throw SepException("Unsupported Z3 sort kind for sep translation: " +
                         zs.to_string());
    }
    cache.emplace(sid, res);
    return res;
  }

  Sort translateZ3DatatypeGroupToSep(const z3::sort &rootSort) {
    unsigned rootId = z3SortId(ctx, rootSort);
    auto existingIt = z3ArrSortCache.find(rootId);
    if (existingIt != z3ArrSortCache.end())
      return existingIt->second;

    std::vector<z3::sort> group;
    std::unordered_set<unsigned> groupIds;
    std::vector<z3::sort> work{rootSort};
    while (!work.empty()) {
      z3::sort cur = work.back();
      work.pop_back();
      unsigned cid = z3SortId(ctx, cur);
      if (cur.sort_kind() != Z3_DATATYPE_SORT || !groupIds.insert(cid).second)
        continue;
      if (z3ArrSortCache.count(cid))
        continue;
      group.push_back(cur);

      unsigned nCtors = Z3_get_datatype_sort_num_constructors(ctx, cur);
      for (unsigned ci = 0; ci < nCtors; ++ci) {
        Z3_func_decl zCtor = Z3_get_datatype_sort_constructor(ctx, cur, ci);
        unsigned nFields = Z3_get_domain_size(ctx, zCtor);
        for (unsigned fi = 0; fi < nFields; ++fi) {
          Z3_func_decl zAcc =
              Z3_get_datatype_sort_constructor_accessor(ctx, cur, ci, fi);
          z3::sort fSort(ctx, Z3_get_range(ctx, zAcc));
          unsigned fid = z3SortId(ctx, fSort);
          if (fSort.sort_kind() == Z3_DATATYPE_SORT && !z3ArrSortCache.count(fid))
            work.push_back(fSort);
        }
      }
    }
    if (group.empty())
      return z3ArrSortCache.at(rootId);

    std::unordered_map<unsigned, std::string> idToDtName;
    for (const auto &zs : group)
      idToDtName[z3SortId(ctx, zs)] = zs.name().str();

    std::vector<DatatypeDecl> decls;
    decls.reserve(group.size());
    for (const auto &zs : group) {
      DatatypeDecl decl;
      decl.name = zs.name().str();
      unsigned nCtors = Z3_get_datatype_sort_num_constructors(ctx, zs);
      for (unsigned ci = 0; ci < nCtors; ++ci) {
        Z3_func_decl zCtor = Z3_get_datatype_sort_constructor(ctx, zs, ci);
        z3::func_decl ctorDecl(ctx, zCtor);
        DatatypeConstructorDecl cDecl;
        cDecl.name = ctorDecl.name().str();

        unsigned nFields = ctorDecl.arity();
        for (unsigned fi = 0; fi < nFields; ++fi) {
          Z3_func_decl zAcc =
              Z3_get_datatype_sort_constructor_accessor(ctx, zs, ci, fi);
          z3::func_decl accDecl(ctx, zAcc);
          z3::sort fSort = accDecl.range();
          unsigned fid = z3SortId(ctx, fSort);
          DatatypeSelectorDecl sDecl;
          sDecl.name = accDecl.name().str();
          auto grpIt = idToDtName.find(fid);
          if (grpIt != idToDtName.end())
            sDecl.sortName = grpIt->second;
          else
            sDecl.sort = toSepSort(fSort, false);
          cDecl.selectors.push_back(std::move(sDecl));
        }
        decl.constructors.push_back(std::move(cDecl));
      }
      decls.push_back(std::move(decl));
    }

    std::vector<Sort> created = tm.mkDatatypeSorts(decls);
    for (size_t i = 0; i < group.size(); ++i) {
      const z3::sort &zs = group[i];
      const Sort &ss = created[i];
      unsigned zid = z3SortId(ctx, zs);
      z3ArrSortCache.emplace(zid, ss);
      sortCache.emplace(ss.getId(), zs);

      DtInfo info{zs, {}, {}, {}, {}, {}};
      unsigned nCtors = Z3_get_datatype_sort_num_constructors(ctx, zs);
      for (unsigned ci = 0; ci < nCtors; ++ci) {
        z3::func_decl ctorDecl(ctx,
                               Z3_get_datatype_sort_constructor(ctx, zs, ci));
        z3::func_decl testDecl(ctx,
                               Z3_get_datatype_sort_recognizer(ctx, zs, ci));
        std::string cname = ctorDecl.name().str();
        info.constructors.emplace(cname, ctorDecl);
        info.testers.emplace(cname, testDecl);
        recognizerToCtorName[Z3_get_ast_id(
            ctx, Z3_func_decl_to_ast(ctx, testDecl))] = cname;
        info.ctorOrder.push_back(cname);

        std::vector<std::string> selNames;
        unsigned nFields = ctorDecl.arity();
        for (unsigned fi = 0; fi < nFields; ++fi) {
          z3::func_decl accDecl(
              ctx, Z3_get_datatype_sort_constructor_accessor(ctx, zs, ci, fi));
          std::string sname = accDecl.name().str();
          info.selectors.emplace(sname, accDecl);
          selNames.push_back(sname);
        }
        info.ctorSelectors.emplace(cname, std::move(selNames));
      }
      dtCache.emplace(ss.getId(), std::move(info));
    }

    return z3ArrSortCache.at(rootId);
  }

  // ---- sep::Term -> z3::expr ---------------------------------------------

  z3::func_decl toZ3FuncDecl(const Term &fnConst) {
    uint64_t id = fnConst.getId();
    auto it = funcCache.find(id);
    if (it != funcCache.end())
      return it->second;

    Sort fs = fnConst.getSort();
    if (!fs.isFunction())
      throw SepException("Expected function sort for func_decl");
    std::vector<Sort> dom = fs.getFunctionDomainSorts();
    z3::sort_vector zdom(ctx);
    for (const auto &d : dom)
      zdom.push_back(toZ3Sort(d));
    z3::sort zcod = toZ3Sort(fs.getFunctionCodomainSort());

    std::string sym;
    if (opts.mangleSymbols) {
      sym = fnConst.getSymbol() + "__f" + std::to_string(id);
    } else {
      sym = fnConst.getSymbol();
      auto nit = usedFuncNames.find(sym);
      if (nit != usedFuncNames.end() && nit->second != id)
        sym = sym + "__f" + std::to_string(id);
      else
        usedFuncNames.emplace(sym, id);
    }

    z3::func_decl fd = ctx.function(sym.c_str(), zdom, zcod);
    funcCache.emplace(id, fd);
    z3FuncCache.emplace(Z3_get_ast_id(ctx, Z3_func_decl_to_ast(ctx, fd)),
                        fnConst);
    return fd;
  }

  z3::expr getNilConst(const Sort &locSort) {
    return ctx.constant(opts.nilSymbol.c_str(), toZ3Sort(locSort));
  }

  z3::expr toZ3Expr(const Term &t,
                    const std::unordered_map<uint64_t, z3::expr> &boundEnv) {
    if (t.isNull())
      throw SepException("Cannot translate null sep::Term to Z3");

    Kind k = t.getKind();
    if (k == Kind::BOUND_VARIABLE) {
      auto it = boundEnv.find(t.getId());
      if (it == boundEnv.end())
        throw SepException("Unbound variable in translation: " + t.getSymbol());
      return it->second;
    }
    if (k == Kind::CONSTANT || k == Kind::VARIABLE) {
      auto it = constCache.find(t.getId());
      if (it != constCache.end())
        return it->second;

      std::string sym;
      if (opts.mangleSymbols) {
        sym = t.getSymbol() + "__c" + std::to_string(t.getId());
      } else {
        sym = t.getSymbol();
        auto nit = usedConstNames.find(sym);
        if (nit != usedConstNames.end() && nit->second != t.getId())
          sym = sym + "__c" + std::to_string(t.getId());
        else
          usedConstNames.emplace(sym, t.getId());
      }
      z3::expr e = ctx.constant(sym.c_str(), toZ3Sort(t.getSort()));
      constCache.emplace(t.getId(), e);
      return e;
    }
    if (k == Kind::SEP_NIL)
      return getNilConst(t.getSort());
    if (k == Kind::SEP_EMP) {
      if (!opts.allowSpatial)
        throw SepException("Unexpected spatial SEP_EMP in pure Z3 translation");
      return ctx.bool_const(opts.empSymbol.c_str());
    }
    if (k == Kind::CONST_BOOLEAN)
      return ctx.bool_val(t.getBooleanValue());
    if (k == Kind::CONST_INTEGER)
      return ctx.int_val(t.getIntegerValue().c_str());
    if (k == Kind::CONST_RATIONAL)
      return ctx.real_val(t.getRealValue().c_str());
    if (k == Kind::CONST_BITVECTOR)
      return ctx.bv_val(bvTermDecimal(t).c_str(), t.getBitVectorSize());
    if (k == Kind::SET_EMPTY)
      return z3::empty_set(toZ3Sort(t.getSort().getSetElementSort()));
    if (k == Kind::CONST_ARRAY)
      return z3::const_array(toZ3Sort(t.getSort().getArrayIndexSort()),
                             toZ3Expr(t[0], boundEnv));

    if (k == Kind::FORALL || k == Kind::EXISTS) {
      std::unordered_map<uint64_t, z3::expr> subEnv = boundEnv;
      z3::expr_vector bvs(ctx);
      for (const auto &v : t[0]) {
        std::string vname =
            opts.mangleSymbols
                ? (v.getSymbol() + "__bv" + std::to_string(nextTempId++))
                : v.getSymbol();
        z3::expr zv = ctx.constant(vname.c_str(), toZ3Sort(v.getSort()));
        bvs.push_back(zv);
        subEnv.insert_or_assign(v.getId(), zv);
      }
      z3::expr body = toZ3Expr(t[1], subEnv);
      return (k == Kind::FORALL) ? z3::forall(bvs, body)
                                 : z3::exists(bvs, body);
    }

    auto arg = [&](size_t i) { return toZ3Expr(t[i], boundEnv); };
    size_t n = t.getNumChildren();

    switch (k) {
    case Kind::SEP_PTO: {
      if (!opts.allowSpatial)
        throw SepException("Unexpected spatial SEP_PTO in pure Z3 translation");
      z3::expr zl = arg(0);
      z3::expr zd = arg(1);
      return z3Pto(zl, zd);
    }
    case Kind::SEP_STAR: {
      if (!opts.allowSpatial)
        throw SepException(
            "Unexpected spatial SEP_STAR in pure Z3 translation");
      z3::expr_vector parts(ctx);
      for (size_t i = 0; i < n; ++i)
        parts.push_back(arg(i));
      return z3Star(parts);
    }
    case Kind::SEP_WAND: {
      if (!opts.allowSpatial)
        throw SepException(
            "Unexpected spatial SEP_WAND in pure Z3 translation");
      return z3Wand(arg(0), arg(1));
    }

    case Kind::NOT:
      return !arg(0);
    case Kind::AND: {
      z3::expr_vector v(ctx);
      for (size_t i = 0; i < n; ++i)
        v.push_back(arg(i));
      return z3::mk_and(v);
    }
    case Kind::OR: {
      z3::expr_vector v(ctx);
      for (size_t i = 0; i < n; ++i)
        v.push_back(arg(i));
      return z3::mk_or(v);
    }
    case Kind::IMPLIES:
      return z3::implies(arg(0), arg(1));
    case Kind::XOR: {
      z3::expr acc = arg(0);
      for (size_t i = 1; i < n; ++i)
        acc = (acc != arg(i));
      return acc;
    }
    case Kind::ITE:
      return z3::ite(arg(0), arg(1), arg(2));
    case Kind::EQUAL:
      return arg(0) == arg(1);
    case Kind::DISTINCT: {
      z3::expr_vector v(ctx);
      for (size_t i = 0; i < n; ++i)
        v.push_back(arg(i));
      return z3::distinct(v);
    }

    case Kind::ADD: {
      z3::expr acc = arg(0);
      for (size_t i = 1; i < n; ++i)
        acc = acc + arg(i);
      return acc;
    }
    case Kind::SUB: {
      z3::expr acc = arg(0);
      for (size_t i = 1; i < n; ++i)
        acc = acc - arg(i);
      return acc;
    }
    case Kind::NEG:
      return -arg(0);
    case Kind::MULT: {
      z3::expr acc = arg(0);
      for (size_t i = 1; i < n; ++i)
        acc = acc * arg(i);
      return acc;
    }
    case Kind::INTS_DIVISION:
    case Kind::DIVISION:
      return arg(0) / arg(1);
    case Kind::INTS_MODULUS:
      return z3::mod(arg(0), arg(1));
    case Kind::ABS:
      return z3::abs(arg(0));
    case Kind::LT:
      return arg(0) < arg(1);
    case Kind::LEQ:
      return arg(0) <= arg(1);
    case Kind::GT:
      return arg(0) > arg(1);
    case Kind::GEQ:
      return arg(0) >= arg(1);
    case Kind::TO_REAL:
      return z3::expr(ctx, Z3_mk_int2real(ctx, arg(0)));
    case Kind::TO_INTEGER:
      return z3::expr(ctx, Z3_mk_real2int(ctx, arg(0)));
    case Kind::IS_INTEGER:
      return z3::expr(ctx, Z3_mk_is_int(ctx, arg(0)));

    case Kind::BITVECTOR_CONCAT: {
      z3::expr acc = arg(0);
      for (size_t i = 1; i < n; ++i)
        acc = z3::concat(acc, arg(i));
      return acc;
    }
    case Kind::BITVECTOR_EXTRACT:
      return arg(0).extract(t.getIndices()[0], t.getIndices()[1]);
    case Kind::BITVECTOR_SIGN_EXTEND:
      return z3::sext(arg(0), t.getIndices()[0]);
    case Kind::BITVECTOR_ZERO_EXTEND:
      return z3::zext(arg(0), t.getIndices()[0]);
    case Kind::BITVECTOR_REPEAT:
      return z3::expr(ctx, Z3_mk_repeat(ctx, t.getIndices()[0], arg(0)));
    case Kind::BITVECTOR_ROTATE_LEFT:
      return z3::expr(ctx, Z3_mk_rotate_left(ctx, t.getIndices()[0], arg(0)));
    case Kind::BITVECTOR_ROTATE_RIGHT:
      return z3::expr(ctx, Z3_mk_rotate_right(ctx, t.getIndices()[0], arg(0)));
    case Kind::BITVECTOR_NOT:
      return ~arg(0);
    case Kind::BITVECTOR_NEG:
      return -arg(0);
    case Kind::BITVECTOR_AND: {
      z3::expr acc = arg(0);
      for (size_t i = 1; i < n; ++i)
        acc = acc & arg(i);
      return acc;
    }
    case Kind::BITVECTOR_OR: {
      z3::expr acc = arg(0);
      for (size_t i = 1; i < n; ++i)
        acc = acc | arg(i);
      return acc;
    }
    case Kind::BITVECTOR_XOR: {
      z3::expr acc = arg(0);
      for (size_t i = 1; i < n; ++i)
        acc = acc ^ arg(i);
      return acc;
    }
    case Kind::BITVECTOR_NAND:
      return z3::expr(ctx, Z3_mk_bvnand(ctx, arg(0), arg(1)));
    case Kind::BITVECTOR_NOR:
      return z3::nor(arg(0), arg(1));
    case Kind::BITVECTOR_XNOR:
      return z3::expr(ctx, Z3_mk_bvxnor(ctx, arg(0), arg(1)));
    case Kind::BITVECTOR_ADD: {
      z3::expr acc = arg(0);
      for (size_t i = 1; i < n; ++i)
        acc = acc + arg(i);
      return acc;
    }
    case Kind::BITVECTOR_SUB: {
      z3::expr acc = arg(0);
      for (size_t i = 1; i < n; ++i)
        acc = acc - arg(i);
      return acc;
    }
    case Kind::BITVECTOR_MULT: {
      z3::expr acc = arg(0);
      for (size_t i = 1; i < n; ++i)
        acc = acc * arg(i);
      return acc;
    }
    case Kind::BITVECTOR_UDIV:
      return z3::udiv(arg(0), arg(1));
    case Kind::BITVECTOR_UREM:
      return z3::urem(arg(0), arg(1));
    case Kind::BITVECTOR_SDIV:
      return arg(0) / arg(1);
    case Kind::BITVECTOR_SREM:
      return z3::srem(arg(0), arg(1));
    case Kind::BITVECTOR_SMOD:
      return z3::expr(ctx, Z3_mk_bvsmod(ctx, arg(0), arg(1)));
    case Kind::BITVECTOR_SHL:
      return z3::shl(arg(0), arg(1));
    case Kind::BITVECTOR_LSHR:
      return z3::lshr(arg(0), arg(1));
    case Kind::BITVECTOR_ASHR:
      return z3::ashr(arg(0), arg(1));
    case Kind::BITVECTOR_ULT:
      return z3::ult(arg(0), arg(1));
    case Kind::BITVECTOR_ULE:
      return z3::ule(arg(0), arg(1));
    case Kind::BITVECTOR_UGT:
      return z3::ugt(arg(0), arg(1));
    case Kind::BITVECTOR_UGE:
      return z3::uge(arg(0), arg(1));
    case Kind::BITVECTOR_SLT:
      return arg(0) < arg(1);
    case Kind::BITVECTOR_SLE:
      return arg(0) <= arg(1);
    case Kind::BITVECTOR_SGT:
      return arg(0) > arg(1);
    case Kind::BITVECTOR_SGE:
      return arg(0) >= arg(1);
    case Kind::BITVECTOR_COMP:
      return z3::ite(arg(0) == arg(1), ctx.bv_val(1, 1), ctx.bv_val(0, 1));
    case Kind::BITVECTOR_UBV_TO_INT:
      return z3::expr(ctx, Z3_mk_bv2int(ctx, arg(0), false));
    case Kind::INT_TO_BITVECTOR:
      return z3::expr(ctx, Z3_mk_int2bv(ctx, t.getIndices()[0], arg(0)));

    case Kind::SELECT:
      return z3::select(arg(0), arg(1));
    case Kind::STORE:
      return z3::store(arg(0), arg(1), arg(2));
    case Kind::SET_SINGLETON: {
      z3::expr e = arg(0);
      return z3::store(z3::empty_set(e.get_sort()), e, ctx.bool_val(true));
    }
    case Kind::SET_UNION:
      return z3::set_union(arg(0), arg(1));
    case Kind::SET_INTER:
      return z3::set_intersect(arg(0), arg(1));
    case Kind::SET_MINUS:
      return z3::set_difference(arg(0), arg(1));
    case Kind::SET_COMPLEMENT:
      return z3::set_complement(arg(0));
    case Kind::SET_MEMBER:
      return z3::select(arg(1), arg(0));
    case Kind::SET_SUBSET:
      return z3::set_subset(arg(0), arg(1));

    case Kind::APPLY_UF: {
      z3::func_decl fd = toZ3FuncDecl(t[0]);
      z3::expr_vector args(ctx);
      for (size_t i = 1; i < n; ++i)
        args.push_back(arg(i));
      return fd(args);
    }

    case Kind::APPLY_CONSTRUCTOR: {
      toZ3Sort(t.getSort());
      const auto &info = dtCache.at(t.getSort().getId());
      const z3::func_decl &ctor = info.constructors.at(t.getOpName());
      z3::expr_vector args(ctx);
      for (size_t i = 0; i < n; ++i)
        args.push_back(arg(i));
      return ctor(args);
    }
    case Kind::APPLY_SELECTOR: {
      Sort dtSort = t[0].getSort();
      toZ3Sort(dtSort);
      const auto &info = dtCache.at(dtSort.getId());
      const z3::func_decl &sel = info.selectors.at(t.getOpName());
      return sel(arg(0));
    }
    case Kind::APPLY_TESTER: {
      Sort dtSort = t[0].getSort();
      toZ3Sort(dtSort);
      const auto &info = dtCache.at(dtSort.getId());
      const z3::func_decl &test = info.testers.at(t.getOpName());
      return test(arg(0));
    }

    default:
      throw SepException("Unexpected kind in Z3Bridge::toZ3Expr");
    }
  }

  // ---- z3::expr -> sep::Term ---------------------------------------------

  Term toSepFuncTerm(const z3::func_decl &fd) {
    unsigned did = Z3_get_ast_id(ctx, Z3_func_decl_to_ast(ctx, fd));
    auto it = z3FuncCache.find(did);
    if (it != z3FuncCache.end())
      return it->second;

    unsigned arity = fd.arity();
    std::vector<Sort> dom;
    dom.reserve(arity);
    for (unsigned i = 0; i < arity; ++i)
      dom.push_back(toSepSort(fd.domain(i), false));
    Sort cod = toSepSort(fd.range(), false);
    Sort fnSort = tm.mkFunctionSort(dom, cod);
    Term fnTerm = tm.mkConst(fnSort, fd.name().str());
    z3FuncCache.emplace(did, fnTerm);
    funcCache.emplace(fnTerm.getId(), fd);
    return fnTerm;
  }

  Term toSepTerm(const z3::expr &ze) {
    if (!static_cast<Z3_ast>(ze))
      throw SepException("Cannot translate null z3::expr to sep::Term");
    collectSetContext(ze);
    std::vector<Term> boundStack;
    return toSepTermRec(ze, boundStack, false);
  }

  Term toSepTermRec(const z3::expr &ze, const std::vector<Term> &boundStack,
                    bool expectSetSort) {
    unsigned id = z3AstId(ctx, ze);
    bool asSet = expectSetSort || (setAstIds.count(id) != 0);

    Z3_ast_kind astKind = Z3_get_ast_kind(ctx, ze);
    if (astKind == Z3_VAR_AST) {
      unsigned idx = Z3_get_index_value(ctx, ze);
      if (idx >= boundStack.size())
        throw SepException("Unbound de Bruijn variable index in Z3 AST");
      return boundStack[boundStack.size() - 1 - idx];
    }

    if (boundStack.empty()) {
      auto &cache = asSet ? z3ClosedAstAsSetCache : z3ClosedAstAsArrayCache;
      auto it = cache.find(id);
      if (it != cache.end())
        return it->second;
    }

    Term res = toSepTermUncached(ze, boundStack, asSet);
    if (boundStack.empty()) {
      auto &cache = asSet ? z3ClosedAstAsSetCache : z3ClosedAstAsArrayCache;
      cache.emplace(id, res);
    }
    return res;
  }

  Term foldBinary(Kind k, const std::vector<Term> &args) {
    Term acc = args[0];
    for (size_t i = 1; i < args.size(); ++i)
      acc = tm.mkTerm(k, {acc, args[i]});
    return acc;
  }

  Term toSepTermUncached(const z3::expr &ze,
                         const std::vector<Term> &boundStack, bool asSet) {
    if (ze.is_quantifier()) {
      Z3_ast qAst = static_cast<Z3_ast>(ze);
      unsigned nb = Z3_get_quantifier_num_bound(ctx, qAst);
      std::vector<Term> vars;
      vars.reserve(nb);
      std::vector<Term> subStack = boundStack;
      for (unsigned i = 0; i < nb; ++i) {
        z3::symbol bsym(ctx, Z3_get_quantifier_bound_name(ctx, qAst, i));
        z3::sort bsort(ctx, Z3_get_quantifier_bound_sort(ctx, qAst, i));
        Term bv = tm.mkVar(toSepSort(bsort, false), bsym.str());
        vars.push_back(bv);
        subStack.push_back(bv);
      }
      Term vlist = tm.mkTerm(Kind::VARIABLE_LIST, vars);
      z3::expr zbody(ctx, Z3_get_quantifier_body(ctx, qAst));
      Term body = toSepTermRec(zbody, subStack, false);
      return tm.mkTerm(ze.is_forall() ? Kind::FORALL : Kind::EXISTS,
                       {vlist, body});
    }

    if (!ze.is_app())
      throw SepException("Unsupported non-application Z3 AST kind");

    z3::func_decl decl = ze.decl();
    Z3_decl_kind dk = decl.decl_kind();
    unsigned nArgs = ze.num_args();
    unsigned id = z3AstId(ctx, ze);

    // Numerals
    if (dk == Z3_OP_TRUE)
      return tm.mkBoolean(true);
    if (dk == Z3_OP_FALSE)
      return tm.mkBoolean(false);
    if (dk == Z3_OP_ANUM || (ze.is_int() && ze.is_numeral())) {
      std::string s = Z3_get_numeral_string(ctx, ze);
      return tm.mkInteger(normalizeZ3IntString(s));
    }
    if (ze.is_real() && ze.is_numeral()) {
      std::string s = Z3_get_numeral_string(ctx, ze);
      return tm.mkReal(normalizeZ3RealString(s));
    }
    if (ze.is_bv() && ze.is_numeral()) {
      std::string s = Z3_get_numeral_string(ctx, ze);
      return tm.mkBitVector(ze.get_sort().bv_size(), s, 10);
    }

    // Spatial primitives & uninterpreted symbols
    if (dk == Z3_OP_UNINTERPRETED) {
      std::string sym = decl.name().str();
      if (opts.allowSpatial) {
        if (nArgs == 0 && ze.get_sort().is_bool() && sym == opts.empSymbol)
          return tm.mkSepEmp();
        if (nArgs == 0 && sym == opts.nilSymbol)
          return tm.mkSepNil(toSepSort(ze.get_sort(), false));
        if (nArgs == 2 && ze.get_sort().is_bool() && sym == "pto") {
          Term l = toSepTermRec(ze.arg(0), boundStack, false);
          Term d = toSepTermRec(ze.arg(1), boundStack, false);
          return tm.mkTerm(Kind::SEP_PTO, {l, d});
        }
        if (ze.get_sort().is_bool() && sym == "sep") {
          bool allBool = true;
          for (unsigned i = 0; i < nArgs; ++i)
            allBool = allBool && ze.arg(i).get_sort().is_bool();
          if (allBool) {
            if (nArgs == 0)
              return tm.mkSepEmp();
            if (nArgs == 1)
              return toSepTermRec(ze.arg(0), boundStack, false);
            std::vector<Term> args;
            args.reserve(nArgs);
            for (unsigned i = 0; i < nArgs; ++i)
              args.push_back(toSepTermRec(ze.arg(i), boundStack, false));
            return tm.mkTerm(Kind::SEP_STAR, args);
          }
        }
        if (nArgs == 2 && ze.get_sort().is_bool() && sym == "wand" &&
            ze.arg(0).get_sort().is_bool() && ze.arg(1).get_sort().is_bool()) {
          Term p = toSepTermRec(ze.arg(0), boundStack, false);
          Term q = toSepTermRec(ze.arg(1), boundStack, false);
          return tm.mkTerm(Kind::SEP_WAND, {p, q});
        }
      }

      if (nArgs == 0) {
        auto &cCache = asSet ? z3ConstAsSetCache : z3ConstAsArrayCache;
        auto it = cCache.find(id);
        if (it != cCache.end())
          return it->second;
        Sort s = toSepSort(ze.get_sort(), asSet);
        Term c = tm.mkConst(s, sym);
        cCache.emplace(id, c);
        constCache.emplace(c.getId(), ze);
        if (!opts.mangleSymbols)
          usedConstNames.emplace(sym, c.getId());
        return c;
      }

      std::vector<Term> args;
      args.reserve(nArgs + 1);
      args.push_back(toSepFuncTerm(decl));
      for (unsigned i = 0; i < nArgs; ++i)
        args.push_back(toSepTermRec(ze.arg(i), boundStack, false));
      return tm.mkTerm(Kind::APPLY_UF, args);
    }

    auto child = [&](unsigned i, bool childAsSet = false) {
      return toSepTermRec(ze.arg(i), boundStack, childAsSet);
    };
    auto collectArgs = [&](bool childAsSet = false) {
      std::vector<Term> args;
      args.reserve(nArgs);
      for (unsigned i = 0; i < nArgs; ++i)
        args.push_back(child(i, childAsSet));
      return args;
    };

    switch (dk) {
    // Core / Boolean
    case Z3_OP_NOT:
      return tm.mkTerm(Kind::NOT, {child(0)});
    case Z3_OP_AND:
      if (nArgs == 0)
        return tm.mkTrue();
      if (nArgs == 1)
        return child(0);
      return tm.mkTerm(Kind::AND, collectArgs());
    case Z3_OP_OR:
      if (nArgs == 0)
        return tm.mkFalse();
      if (nArgs == 1)
        return child(0);
      return tm.mkTerm(Kind::OR, collectArgs());
    case Z3_OP_XOR:
      if (nArgs == 1)
        return child(0);
      return tm.mkTerm(Kind::XOR, collectArgs());
    case Z3_OP_IMPLIES:
      return tm.mkTerm(Kind::IMPLIES, {child(0), child(1)});
    case Z3_OP_ITE:
      return tm.mkTerm(Kind::ITE, {child(0), child(1, asSet), child(2, asSet)});
    case Z3_OP_EQ:
    case Z3_OP_IFF: {
      bool pairAsSet =
          setAstIds.count(z3AstId(ctx, ze.arg(0))) ||
          setAstIds.count(z3AstId(ctx, ze.arg(1)));
      return tm.mkTerm(Kind::EQUAL, {child(0, pairAsSet), child(1, pairAsSet)});
    }
    case Z3_OP_DISTINCT: {
      bool anySet = false;
      for (unsigned i = 0; i < nArgs; ++i)
        anySet = anySet || setAstIds.count(z3AstId(ctx, ze.arg(i)));
      return tm.mkTerm(Kind::DISTINCT, collectArgs(anySet));
    }

    // Arithmetic
    case Z3_OP_ADD:
      if (nArgs == 1)
        return child(0);
      return tm.mkTerm(Kind::ADD, collectArgs());
    case Z3_OP_SUB:
      if (nArgs == 1)
        return tm.mkTerm(Kind::NEG, {child(0)});
      return tm.mkTerm(Kind::SUB, collectArgs());
    case Z3_OP_UMINUS:
      return tm.mkTerm(Kind::NEG, {child(0)});
    case Z3_OP_MUL:
      if (nArgs == 1)
        return child(0);
      return tm.mkTerm(Kind::MULT, collectArgs());
    case Z3_OP_IDIV:
      return tm.mkTerm(Kind::INTS_DIVISION, {child(0), child(1)});
    case Z3_OP_DIV:
      return tm.mkTerm(Kind::DIVISION, {child(0), child(1)});
    case Z3_OP_MOD:
      return tm.mkTerm(Kind::INTS_MODULUS, {child(0), child(1)});
    case Z3_OP_REM: {
      Term a = child(0), b = child(1);
      Term zero = tm.mkInteger(0);
      Term posM = tm.mkTerm(Kind::INTS_MODULUS, {a, b});
      return tm.mkTerm(Kind::ITE,
                       {tm.mkTerm(Kind::GEQ, {b, zero}), posM,
                        tm.mkTerm(Kind::NEG, {posM})});
    }
    case Z3_OP_LT:
      return tm.mkTerm(Kind::LT, {child(0), child(1)});
    case Z3_OP_LE:
      return tm.mkTerm(Kind::LEQ, {child(0), child(1)});
    case Z3_OP_GT:
      return tm.mkTerm(Kind::GT, {child(0), child(1)});
    case Z3_OP_GE:
      return tm.mkTerm(Kind::GEQ, {child(0), child(1)});
    case Z3_OP_TO_REAL:
      return tm.mkTerm(Kind::TO_REAL, {child(0)});
    case Z3_OP_TO_INT:
      return tm.mkTerm(Kind::TO_INTEGER, {child(0)});
    case Z3_OP_IS_INT:
      return tm.mkTerm(Kind::IS_INTEGER, {child(0)});

    // Bit-vectors
    case Z3_OP_CONCAT:
      return tm.mkTerm(Kind::BITVECTOR_CONCAT, collectArgs());
    case Z3_OP_EXTRACT: {
      uint32_t hi = static_cast<uint32_t>(
          Z3_get_decl_int_parameter(ctx, decl, 0));
      uint32_t lo = static_cast<uint32_t>(
          Z3_get_decl_int_parameter(ctx, decl, 1));
      return tm.mkTerm(Kind::BITVECTOR_EXTRACT, {hi, lo}, {child(0)});
    }
    case Z3_OP_SIGN_EXT: {
      uint32_t w = static_cast<uint32_t>(
          Z3_get_decl_int_parameter(ctx, decl, 0));
      return tm.mkTerm(Kind::BITVECTOR_SIGN_EXTEND, {w}, {child(0)});
    }
    case Z3_OP_ZERO_EXT: {
      uint32_t w = static_cast<uint32_t>(
          Z3_get_decl_int_parameter(ctx, decl, 0));
      return tm.mkTerm(Kind::BITVECTOR_ZERO_EXTEND, {w}, {child(0)});
    }
    case Z3_OP_REPEAT: {
      uint32_t k = static_cast<uint32_t>(
          Z3_get_decl_int_parameter(ctx, decl, 0));
      return tm.mkTerm(Kind::BITVECTOR_REPEAT, {k}, {child(0)});
    }
    case Z3_OP_ROTATE_LEFT: {
      uint32_t k = static_cast<uint32_t>(
          Z3_get_decl_int_parameter(ctx, decl, 0));
      return tm.mkTerm(Kind::BITVECTOR_ROTATE_LEFT, {k}, {child(0)});
    }
    case Z3_OP_ROTATE_RIGHT: {
      uint32_t k = static_cast<uint32_t>(
          Z3_get_decl_int_parameter(ctx, decl, 0));
      return tm.mkTerm(Kind::BITVECTOR_ROTATE_RIGHT, {k}, {child(0)});
    }
    case Z3_OP_BNOT:
      return tm.mkTerm(Kind::BITVECTOR_NOT, {child(0)});
    case Z3_OP_BNEG:
      return tm.mkTerm(Kind::BITVECTOR_NEG, {child(0)});
    case Z3_OP_BAND:
      return tm.mkTerm(Kind::BITVECTOR_AND, collectArgs());
    case Z3_OP_BOR:
      return tm.mkTerm(Kind::BITVECTOR_OR, collectArgs());
    case Z3_OP_BXOR:
      return tm.mkTerm(Kind::BITVECTOR_XOR, collectArgs());
    case Z3_OP_BNAND:
      return tm.mkTerm(Kind::BITVECTOR_NAND, {child(0), child(1)});
    case Z3_OP_BNOR:
      return tm.mkTerm(Kind::BITVECTOR_NOR, {child(0), child(1)});
    case Z3_OP_BXNOR:
      return tm.mkTerm(Kind::BITVECTOR_XNOR, {child(0), child(1)});
    case Z3_OP_BADD:
      return tm.mkTerm(Kind::BITVECTOR_ADD, collectArgs());
    case Z3_OP_BSUB:
      return tm.mkTerm(Kind::BITVECTOR_SUB, collectArgs());
    case Z3_OP_BMUL:
      return tm.mkTerm(Kind::BITVECTOR_MULT, collectArgs());
    case Z3_OP_BUDIV:
    case Z3_OP_BUDIV_I:
      return tm.mkTerm(Kind::BITVECTOR_UDIV, {child(0), child(1)});
    case Z3_OP_BUREM:
    case Z3_OP_BUREM_I:
      return tm.mkTerm(Kind::BITVECTOR_UREM, {child(0), child(1)});
    case Z3_OP_BSDIV:
    case Z3_OP_BSDIV_I:
      return tm.mkTerm(Kind::BITVECTOR_SDIV, {child(0), child(1)});
    case Z3_OP_BSREM:
    case Z3_OP_BSREM_I:
      return tm.mkTerm(Kind::BITVECTOR_SREM, {child(0), child(1)});
    case Z3_OP_BSMOD:
    case Z3_OP_BSMOD_I:
      return tm.mkTerm(Kind::BITVECTOR_SMOD, {child(0), child(1)});
    case Z3_OP_BSHL:
      return tm.mkTerm(Kind::BITVECTOR_SHL, {child(0), child(1)});
    case Z3_OP_BLSHR:
      return tm.mkTerm(Kind::BITVECTOR_LSHR, {child(0), child(1)});
    case Z3_OP_BASHR:
      return tm.mkTerm(Kind::BITVECTOR_ASHR, {child(0), child(1)});
    case Z3_OP_ULT:
      return tm.mkTerm(Kind::BITVECTOR_ULT, {child(0), child(1)});
    case Z3_OP_ULEQ:
      return tm.mkTerm(Kind::BITVECTOR_ULE, {child(0), child(1)});
    case Z3_OP_UGT:
      return tm.mkTerm(Kind::BITVECTOR_UGT, {child(0), child(1)});
    case Z3_OP_UGEQ:
      return tm.mkTerm(Kind::BITVECTOR_UGE, {child(0), child(1)});
    case Z3_OP_SLT:
      return tm.mkTerm(Kind::BITVECTOR_SLT, {child(0), child(1)});
    case Z3_OP_SLEQ:
      return tm.mkTerm(Kind::BITVECTOR_SLE, {child(0), child(1)});
    case Z3_OP_SGT:
      return tm.mkTerm(Kind::BITVECTOR_SGT, {child(0), child(1)});
    case Z3_OP_SGEQ:
      return tm.mkTerm(Kind::BITVECTOR_SGE, {child(0), child(1)});
    case Z3_OP_BCOMP:
      return tm.mkTerm(Kind::BITVECTOR_COMP, {child(0), child(1)});
    case Z3_OP_BV2INT:
      return tm.mkTerm(Kind::BITVECTOR_UBV_TO_INT, {child(0)});
    case Z3_OP_INT2BV:
      return tm.mkTerm(Kind::INT_TO_BITVECTOR, {ze.get_sort().bv_size()},
                       {child(0)});

    // Arrays & sets
    case Z3_OP_CONST_ARRAY: {
      if (asSet && ze.arg(0).is_bool()) {
        Sort setS = toSepSort(ze.get_sort(), true);
        if (ze.arg(0).is_false())
          return tm.mkEmptySet(setS);
        if (ze.arg(0).is_true())
          return tm.mkTerm(Kind::SET_COMPLEMENT, {tm.mkEmptySet(setS)});
      }
      Sort arrS = toSepSort(ze.get_sort(), false);
      return tm.mkConstArray(arrS, child(0));
    }
    case Z3_OP_SELECT: {
      bool baseAsSet = setAstIds.count(z3AstId(ctx, ze.arg(0))) != 0;
      if (baseAsSet)
        return tm.mkTerm(Kind::SET_MEMBER, {child(1), child(0, true)});
      return tm.mkTerm(Kind::SELECT, {child(0), child(1)});
    }
    case Z3_OP_STORE: {
      if (asSet || setAstIds.count(z3AstId(ctx, ze.arg(0)))) {
        Term base = child(0, true);
        Term elem = child(1);
        Term sing = tm.mkTerm(Kind::SET_SINGLETON, {elem});
        if (ze.arg(2).is_true()) {
          if (base.getKind() == Kind::SET_EMPTY)
            return sing;
          return tm.mkTerm(Kind::SET_UNION, {base, sing});
        }
        if (ze.arg(2).is_false())
          return tm.mkTerm(Kind::SET_MINUS, {base, sing});
        return tm.mkTerm(Kind::ITE,
                         {child(2), tm.mkTerm(Kind::SET_UNION, {base, sing}),
                          tm.mkTerm(Kind::SET_MINUS, {base, sing})});
      }
      return tm.mkTerm(Kind::STORE, {child(0), child(1), child(2)});
    }
    case Z3_OP_SET_UNION:
      return foldBinary(Kind::SET_UNION, collectArgs(true));
    case Z3_OP_SET_INTERSECT:
      return foldBinary(Kind::SET_INTER, collectArgs(true));
    case Z3_OP_SET_DIFFERENCE:
      return tm.mkTerm(Kind::SET_MINUS, {child(0, true), child(1, true)});
    case Z3_OP_SET_COMPLEMENT:
      return tm.mkTerm(Kind::SET_COMPLEMENT, {child(0, true)});
    case Z3_OP_SET_SUBSET:
      return tm.mkTerm(Kind::SET_SUBSET, {child(0, true), child(1, true)});

    // Datatypes
    case Z3_OP_DT_CONSTRUCTOR: {
      Sort dtS = toSepSort(ze.get_sort(), false);
      return tm.mkNamedOpTerm(Kind::APPLY_CONSTRUCTOR, decl.name().str(), dtS,
                              collectArgs());
    }
    case Z3_OP_DT_ACCESSOR: {
      toSepSort(ze.arg(0).get_sort(), false);
      Sort retS = toSepSort(ze.get_sort(), false);
      return tm.mkNamedOpTerm(Kind::APPLY_SELECTOR, decl.name().str(), retS,
                              {child(0)});
    }
    case Z3_OP_DT_IS:
    case Z3_OP_DT_RECOGNISER: {
      toSepSort(ze.arg(0).get_sort(), false);
      unsigned recAstId = Z3_get_ast_id(ctx, Z3_func_decl_to_ast(ctx, decl));
      std::string cname;
      auto rIt = recognizerToCtorName.find(recAstId);
      if (rIt != recognizerToCtorName.end()) {
        cname = rIt->second;
      } else if (Z3_get_decl_num_parameters(ctx, decl) > 0 &&
                 Z3_get_decl_parameter_kind(ctx, decl, 0) ==
                     Z3_PARAMETER_FUNC_DECL) {
        z3::func_decl cdecl(ctx, Z3_get_decl_func_decl_parameter(ctx, decl, 0));
        cname = cdecl.name().str();
      } else {
        cname = decl.name().str();
        if (cname.rfind("is-", 0) == 0)
          cname = cname.substr(3);
      }
      return tm.mkNamedOpTerm(Kind::APPLY_TESTER, cname, tm.getBooleanSort(),
                              {child(0)});
    }

    default:
      throw SepException("Unsupported Z3 operator in sep translation: " +
                         decl.name().str());
    }
  }

  // ---- Z3 model value -> sep::Term ---------------------------------------

  Term valueFromZ3(const z3::expr &e, const Sort &s) {
    switch (s.getKind()) {
    case SortKind::BOOL:
      return tm.mkBoolean(e.is_true());
    case SortKind::INT: {
      std::string str;
      if (!e.is_numeral(str))
        str = e.get_decimal_string(0);
      return tm.mkInteger(normalizeZ3IntString(str));
    }
    case SortKind::REAL: {
      std::string str;
      if (e.is_numeral(str))
        return tm.mkReal(normalizeZ3RealString(str));
      return tm.mkReal(normalizeZ3RealString(e.to_string()));
    }
    case SortKind::BITVECTOR: {
      std::string dec;
      if (!e.is_numeral(dec))
        dec = e.get_decimal_string(0);
      return tm.mkBitVector(s.getBitVectorSize(), dec, 10);
    }
    case SortKind::UNINTERPRETED: {
      std::string name = e.to_string();
      auto it = uninterpValCache.find(name);
      if (it != uninterpValCache.end())
        return it->second;
      Term v = tm.mkConst(s, name);
      uninterpValCache.emplace(name, v);
      return v;
    }
    case SortKind::DATATYPE: {
      toZ3Sort(s);
      const auto &info = dtCache.at(s.getId());
      if (e.is_app()) {
        std::string cname = e.decl().name().str();
        auto cIt = info.ctorSelectors.find(cname);
        if (cIt != info.ctorSelectors.end()) {
          const auto &decl = s.getDatatypeDecl();
          for (const auto &c : decl.constructors) {
            if (c.name == cname) {
              std::vector<Term> args;
              for (unsigned i = 0; i < e.num_args(); ++i)
                args.push_back(valueFromZ3(e.arg(i), c.selectors[i].sort));
              return tm.mkNamedOpTerm(Kind::APPLY_CONSTRUCTOR, cname, s, args);
            }
          }
        }
      }
      return tm.mkConst(s, e.to_string());
    }
    case SortKind::ARRAY: {
      if (e.is_app()) {
        Z3_decl_kind dk = e.decl().decl_kind();
        if (dk == Z3_OP_CONST_ARRAY && e.num_args() == 1) {
          return tm.mkConstArray(
              s, valueFromZ3(e.arg(0), s.getArrayElementSort()));
        }
        if (dk == Z3_OP_STORE && e.num_args() == 3) {
          return tm.mkTerm(
              Kind::STORE,
              {valueFromZ3(e.arg(0), s),
               valueFromZ3(e.arg(1), s.getArrayIndexSort()),
               valueFromZ3(e.arg(2), s.getArrayElementSort())});
        }
      }
      return tm.mkConst(s, e.to_string());
    }
    case SortKind::SET: {
      if (e.is_app()) {
        Z3_decl_kind dk = e.decl().decl_kind();
        if (dk == Z3_OP_CONST_ARRAY && e.num_args() == 1) {
          if (e.arg(0).is_false())
            return tm.mkEmptySet(s);
          if (e.arg(0).is_true())
            return tm.mkTerm(Kind::SET_COMPLEMENT, {tm.mkEmptySet(s)});
        }
        if (dk == Z3_OP_STORE && e.num_args() == 3) {
          Term base = valueFromZ3(e.arg(0), s);
          Term elem = valueFromZ3(e.arg(1), s.getSetElementSort());
          Term sing = tm.mkTerm(Kind::SET_SINGLETON, {elem});
          if (e.arg(2).is_true()) {
            return (base.getKind() == Kind::SET_EMPTY)
                       ? sing
                       : tm.mkTerm(Kind::SET_UNION, {base, sing});
          }
          if (e.arg(2).is_false())
            return tm.mkTerm(Kind::SET_MINUS, {base, sing});
        }
        if (dk == Z3_OP_SET_UNION && e.num_args() == 2) {
          return tm.mkTerm(Kind::SET_UNION,
                           {valueFromZ3(e.arg(0), s), valueFromZ3(e.arg(1), s)});
        }
        if (dk == Z3_OP_SET_INTERSECT && e.num_args() == 2) {
          return tm.mkTerm(Kind::SET_INTER,
                           {valueFromZ3(e.arg(0), s), valueFromZ3(e.arg(1), s)});
        }
        if (dk == Z3_OP_SET_DIFFERENCE && e.num_args() == 2) {
          return tm.mkTerm(Kind::SET_MINUS,
                           {valueFromZ3(e.arg(0), s), valueFromZ3(e.arg(1), s)});
        }
        if (dk == Z3_OP_SET_COMPLEMENT && e.num_args() == 1) {
          return tm.mkTerm(Kind::SET_COMPLEMENT, {valueFromZ3(e.arg(0), s)});
        }
      }
      return tm.mkConst(s, e.to_string());
    }
    default:
      return tm.mkConst(s, e.to_string());
    }
  }
};

// ---------------------------------------------------------------------------
// Z3Bridge Public Forwarding
// ---------------------------------------------------------------------------

Z3Bridge::Z3Bridge(TermManager &tm, z3::context &ctx, Z3BridgeOptions opts)
    : d_tm(tm), d_ctx(ctx),
      d_impl(std::make_unique<Impl>(tm, ctx, std::move(opts))) {}

Z3Bridge::~Z3Bridge() = default;

void Z3Bridge::collectSetContext(const z3::expr &ze) {
  d_impl->collectSetContext(ze);
}

Sort Z3Bridge::toSepSort(const z3::sort &zs, bool asSetSort) {
  return d_impl->toSepSort(zs, asSetSort);
}

z3::sort Z3Bridge::toZ3Sort(const Sort &s) { return d_impl->toZ3Sort(s); }

z3::func_decl Z3Bridge::toZ3FuncDecl(const Term &fnConst) {
  return d_impl->toZ3FuncDecl(fnConst);
}

z3::expr Z3Bridge::getNilConst(const Sort &locSort) {
  return d_impl->getNilConst(locSort);
}

Term Z3Bridge::toSepTerm(const z3::expr &ze) { return d_impl->toSepTerm(ze); }

z3::expr Z3Bridge::toZ3Expr(const Term &t) { return d_impl->toZ3Expr(t, {}); }

z3::expr Z3Bridge::toZ3Expr(
    const Term &t, const std::unordered_map<uint64_t, z3::expr> &boundEnv) {
  return d_impl->toZ3Expr(t, boundEnv);
}

Term Z3Bridge::valueFromZ3(const z3::expr &e, const Sort &s) {
  return d_impl->valueFromZ3(e, s);
}

void Z3Bridge::clearCaches() { d_impl->clear(); }

// ---------------------------------------------------------------------------
// Direct z3::expr SL Constructors & Stateless Helpers
// ---------------------------------------------------------------------------

z3::expr z3Emp(z3::context &ctx) { return ctx.bool_const("sep.emp"); }

z3::expr z3Nil(const z3::sort &locSort) {
  return locSort.ctx().constant("sep.nil", locSort);
}

z3::expr z3Pto(const z3::expr &loc, const z3::expr &data) {
  z3::context &ctx = loc.ctx();
  z3::func_decl fd =
      ctx.function("pto", loc.get_sort(), data.get_sort(), ctx.bool_sort());
  return fd(loc, data);
}

z3::expr z3Star(const z3::expr_vector &parts) {
  z3::context &ctx = parts.ctx();
  if (parts.empty())
    return z3Emp(ctx);
  if (parts.size() == 1)
    return parts[0];
  z3::sort_vector dom(ctx);
  for (unsigned i = 0; i < parts.size(); ++i)
    dom.push_back(ctx.bool_sort());
  z3::func_decl fd = ctx.function("sep", dom, ctx.bool_sort());
  return fd(parts);
}

z3::expr z3Star(const std::vector<z3::expr> &parts) {
  if (parts.empty())
    throw SepException("z3Star(vector) requires at least one part");
  z3::context &ctx = parts[0].ctx();
  z3::expr_vector vec(ctx);
  for (const auto &p : parts)
    vec.push_back(p);
  return z3Star(vec);
}

z3::expr z3Wand(const z3::expr &antecedent, const z3::expr &consequent) {
  z3::context &ctx = antecedent.ctx();
  z3::func_decl fd =
      ctx.function("wand", ctx.bool_sort(), ctx.bool_sort(), ctx.bool_sort());
  return fd(antecedent, consequent);
}

Sort toSepSort(TermManager &tm, const z3::sort &zs) {
  Z3Bridge bridge(tm, zs.ctx());
  return bridge.toSepSort(zs);
}

z3::sort toZ3Sort(z3::context &ctx, const Sort &s) {
  TermManager tm;
  Z3Bridge bridge(tm, ctx);
  return bridge.toZ3Sort(s);
}

Term toSepTerm(TermManager &tm, const z3::expr &ze) {
  Z3Bridge bridge(tm, ze.ctx());
  return bridge.toSepTerm(ze);
}

z3::expr toZ3Expr(z3::context &ctx, const Term &term) {
  TermManager tm;
  Z3Bridge bridge(tm, ctx);
  return bridge.toZ3Expr(term);
}

// ---------------------------------------------------------------------------
// Z3SepSolver Implementation
// ---------------------------------------------------------------------------

struct Z3SepSolver::Impl {
  z3::context &ctx;
  std::string logic = "QF_ALL";
  bool hasCustomLogic = false;
  std::vector<std::pair<std::string, std::string>> options{
      {"produce-models", "true"}};

  bool hasHeap = false;
  z3::sort locSort;
  z3::sort dataSort;

  std::vector<z3::expr> assertions;
  std::vector<size_t> scopeMarks;

  Result lastResult;
  std::unique_ptr<TermManager> lastTm;
  std::unique_ptr<Z3Bridge> lastBridge;
  std::unique_ptr<Solver> lastSlv;

  explicit Impl(z3::context &c)
      : ctx(c), locSort(c), dataSort(c) {}

  void invalidateSolveState() {
    lastResult = Result();
    lastSlv.reset();
    lastBridge.reset();
    lastTm.reset();
  }
};

Z3SepSolver::Z3SepSolver(z3::context &ctx)
    : d_ctx(ctx), d_impl(std::make_unique<Impl>(ctx)) {}

Z3SepSolver::~Z3SepSolver() = default;

void Z3SepSolver::setLogic(const std::string &logic) {
  d_impl->logic = logic;
  d_impl->hasCustomLogic = true;
  d_impl->invalidateSolveState();
}

void Z3SepSolver::setOption(const std::string &option,
                            const std::string &value) {
  std::string key = option;
  if (!key.empty() && key[0] == ':')
    key = key.substr(1);
  for (auto &kv : d_impl->options) {
    if (kv.first == key) {
      kv.second = value;
      return;
    }
  }
  d_impl->options.emplace_back(key, value);
}

void Z3SepSolver::declareHeap(const z3::sort &locSort,
                              const z3::sort &dataSort) {
  d_impl->hasHeap = true;
  d_impl->locSort = locSort;
  d_impl->dataSort = dataSort;
  d_impl->invalidateSolveState();
}

bool Z3SepSolver::hasHeap() const { return d_impl->hasHeap; }

z3::expr Z3SepSolver::nil() const {
  if (!d_impl->hasHeap)
    throw SepException("Heap must be declared before calling nil() without sort");
  return z3Nil(d_impl->locSort);
}

void Z3SepSolver::add(const z3::expr &constraint) {
  if (!static_cast<Z3_ast>(constraint) || !constraint.is_bool())
    throw SepException("Z3SepSolver::add expects a Boolean z3::expr");
  d_impl->assertions.push_back(constraint);
  d_impl->invalidateSolveState();
}

void Z3SepSolver::add(const z3::expr_vector &constraints) {
  for (unsigned i = 0; i < constraints.size(); ++i)
    add(constraints[i]);
}

void Z3SepSolver::add(const std::vector<z3::expr> &constraints) {
  for (const auto &c : constraints)
    add(c);
}

void Z3SepSolver::addFrom(const z3::solver &z3Solver) {
  add(z3Solver.assertions());
}

void Z3SepSolver::push(unsigned nscopes) {
  for (unsigned i = 0; i < nscopes; ++i)
    d_impl->scopeMarks.push_back(d_impl->assertions.size());
}

void Z3SepSolver::pop(unsigned nscopes) {
  if (nscopes > d_impl->scopeMarks.size())
    throw SepException("pop depth exceeds push depth");
  for (unsigned i = 0; i < nscopes; ++i) {
    size_t sz = d_impl->scopeMarks.back();
    d_impl->scopeMarks.pop_back();
    d_impl->assertions.erase(d_impl->assertions.begin() + sz,
                             d_impl->assertions.end());
  }
  d_impl->invalidateSolveState();
}

void Z3SepSolver::resetAssertions() {
  d_impl->assertions.clear();
  d_impl->scopeMarks.clear();
  d_impl->invalidateSolveState();
}

void Z3SepSolver::reset() {
  d_impl->logic = "QF_ALL";
  d_impl->hasCustomLogic = false;
  d_impl->hasHeap = false;
  d_impl->locSort = z3::sort(d_ctx);
  d_impl->dataSort = z3::sort(d_ctx);
  resetAssertions();
}

z3::expr_vector Z3SepSolver::assertions() const {
  z3::expr_vector vec(d_ctx);
  for (const auto &a : d_impl->assertions)
    vec.push_back(a);
  return vec;
}

z3::check_result Z3SepSolver::check() {
  d_impl->invalidateSolveState();
  d_impl->lastTm = std::make_unique<TermManager>();
  d_impl->lastBridge = std::make_unique<Z3Bridge>(*d_impl->lastTm, d_ctx);
  d_impl->lastSlv = std::make_unique<Solver>(*d_impl->lastTm);

  TermManager &tm = *d_impl->lastTm;
  Z3Bridge &bridge = *d_impl->lastBridge;
  Solver &slv = *d_impl->lastSlv;

  // Infer quantified vs QF logic automatically when user did not explicitly override
  if (d_impl->hasCustomLogic) {
    slv.setLogic(d_impl->logic);
  } else {
    bool anyQuant = false;
    for (const auto &a : d_impl->assertions) {
      std::vector<z3::expr> st{a};
      std::unordered_set<unsigned> seen;
      while (!st.empty() && !anyQuant) {
        z3::expr cur = st.back();
        st.pop_back();
        if (!seen.insert(z3AstId(d_ctx, cur)).second)
          continue;
        if (cur.is_quantifier()) {
          anyQuant = true;
          break;
        }
        if (cur.is_app()) {
          for (unsigned i = 0; i < cur.num_args(); ++i)
            st.push_back(cur.arg(i));
        }
      }
    }
    slv.setLogic(anyQuant ? "ALL" : "QF_ALL");
  }

  for (const auto &kv : d_impl->options) {
    if (kv.first == "incremental")
      continue;
    slv.setOption(kv.first, kv.second);
  }

  if (d_impl->hasHeap) {
    slv.declareSepHeap(bridge.toSepSort(d_impl->locSort),
                       bridge.toSepSort(d_impl->dataSort));
  }

  for (const auto &a : d_impl->assertions)
    bridge.collectSetContext(a);
  for (const auto &a : d_impl->assertions)
    slv.assertFormula(bridge.toSepTerm(a));

  d_impl->lastResult = slv.checkSat();
  if (d_impl->lastResult.isSat())
    return z3::sat;
  if (d_impl->lastResult.isUnsat())
    return z3::unsat;
  return z3::unknown;
}

Result Z3SepSolver::lastResult() const { return d_impl->lastResult; }

z3::expr Z3SepSolver::eval(const z3::expr &expr) const {
  if (!d_impl->lastSlv || !d_impl->lastBridge)
    throw SepException("eval() requires a prior check() call");
  Term t = d_impl->lastBridge->toSepTerm(expr);
  Term val = d_impl->lastSlv->getValue(t);
  return d_impl->lastBridge->toZ3Expr(val);
}

z3::expr Z3SepSolver::getHeap() const {
  if (!d_impl->lastSlv || !d_impl->lastBridge)
    throw SepException("getHeap() requires a prior check() call");
  return d_impl->lastBridge->toZ3Expr(d_impl->lastSlv->getValueSepHeap());
}

z3::expr Z3SepSolver::getNilValue() const {
  if (!d_impl->lastSlv || !d_impl->lastBridge)
    throw SepException("getNilValue() requires a prior check() call");
  return d_impl->lastBridge->toZ3Expr(d_impl->lastSlv->getValueSepNil());
}

std::vector<std::pair<z3::expr, z3::expr>> Z3SepSolver::getHeapEntries() const {
  if (!d_impl->lastSlv || !d_impl->lastBridge)
    throw SepException("getHeapEntries() requires a prior check() call");
  Term heap = d_impl->lastSlv->getValueSepHeap();
  std::vector<std::pair<z3::expr, z3::expr>> out;
  auto pushPto = [&](const Term &pto) {
    if (pto.getKind() != Kind::SEP_PTO || pto.getNumChildren() != 2)
      return;
    out.emplace_back(d_impl->lastBridge->toZ3Expr(pto[0]),
                     d_impl->lastBridge->toZ3Expr(pto[1]));
  };
  if (heap.getKind() == Kind::SEP_PTO) {
    pushPto(heap);
  } else if (heap.getKind() == Kind::SEP_STAR) {
    for (const Term &c : heap)
      pushPto(c);
  }
  return out;
}

std::string Z3SepSolver::getModelString() const {
  if (!d_impl->lastSlv)
    throw SepException("getModelString() requires a prior check() call");
  return d_impl->lastSlv->getModelString();
}

} // namespace lotus::sep
