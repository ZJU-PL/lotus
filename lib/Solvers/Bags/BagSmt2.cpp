#include "Solvers/Bags/BagSmt2.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>

namespace lotus::bags {
namespace {
using namespace z3;
using std::string;
using Args = std::vector<expr>;
using Env = std::map<string, expr>;
void require(bool ok, const string &message) {
  if (!ok)
    throw std::invalid_argument(message);
}

// Z3 4.8 exposes datatype introspection through the C API only.
func_decl constructor(const sort &ty, unsigned index) {
  return to_func_decl(ty.ctx(),
                      Z3_get_datatype_sort_constructor(ty.ctx(), ty, index));
}

func_decl recognizer(const sort &ty, unsigned index) {
  return to_func_decl(ty.ctx(),
                      Z3_get_datatype_sort_recognizer(ty.ctx(), ty, index));
}

func_decl accessor(const sort &ty, unsigned ctor, unsigned field) {
  return to_func_decl(ty.ctx(), Z3_get_datatype_sort_constructor_accessor(
                                    ty.ctx(), ty, ctor, field));
}

// Keep the original spelling of literals (including unbounded integers).
struct Node {
  string atom;
  std::vector<Node> items;
  const Node &operator[](size_t index) const { return items.at(index); }
  string head() const { return items.empty() ? "" : items.front().atom; }
  string str() const {
    if (!atom.empty())
      return atom;
    string result = "(";
    for (auto &item : items) {
      if (result.size() > 1)
        result += " ";
      result += item.str();
    }
    return result + ")";
  }
};

int skip(std::istream &in) {
  while ((in >> std::ws).peek() == ';') {
    string line;
    std::getline(in, line);
  }
  return in.peek();
}

Node read(std::istream &in, unsigned depth = 0) {
  require(depth < 512, "nesting limit exceeded");
  int ch = skip(in);
  require(ch != EOF && ch != ')', "unexpected end of expression");
  Node n;
  if (ch == '(') {
    in.get();
    while (skip(in) != ')')
      n.items.push_back(read(in, depth + 1));
    in.get();
  } else if (ch == '"' || ch == '|') {
    n.atom += char(in.get());
    while (true) {
      int c = in.get();
      require(c != EOF, "unterminated literal");
      n.atom += char(c);
      if (c != ch)
        continue;
      if (ch != '"' || in.peek() != '"')
        break;
      n.atom += char(in.get());
    }
  } else {
    while (ch != EOF && !std::isspace(ch) && ch != '(' && ch != ')' &&
           ch != ';') {
      n.atom += char(in.get());
      ch = in.peek();
    }
  }
  return n;
}

unsigned number(const Node &n) {
  require(!n.atom.empty() &&
              n.atom.find_first_not_of("0123456789") == string::npos,
          "expected unsigned integer");
  auto v = std::stoul(n.atom);
  require(v <= UINT_MAX, "integer out of range");
  return v;
}

struct Function {
  std::vector<sort> inputs;
  sort output;
  const Node *params = nullptr, *body = nullptr;
  std::optional<func_decl> uf;
};

class Encoder {
  BagTheory &t;
  context &c;
  std::map<string, sort> types, declarations;
  std::map<string, Function> functions;
  std::map<string, const Node *> definitions;
  std::set<string> expanding;
  Env globals, groups;
  std::map<const Node *, expr> requested;
  std::map<unsigned, string> names;
  std::vector<const Node *> assertions;

  sort type(const Node &n);
  sort record(const std::vector<sort> &fields, bool nullable = false);
  expr tuple(const Args &args);
  Args fields(expr e);
  expr term(const Node &n, const Env &env = {});
  expr global(const string &name);
  expr call(const Node &f, const Args &args, const Env &env);
  expr body(const Node &params, const Node &value, const Args &args, Env env);
  expr scalar(const string &op, const Args &a, const Node &n);
  expr table(const string &op, const Node &n, const Env &env);
  string typeName(sort ty);
  string show(expr e, const model &m);

public:
  explicit Encoder(BagTheory &theory) : t(theory), c(t.ctx) {}
  void encode(const std::vector<const Node *> &commands,
              const std::vector<const Node *> &queries);
  void query(const Node &n, const model &m, std::ostream &out);
};

string Encoder::typeName(sort ty) {
  if (ty.is_array())
    return "(Bag " + typeName(ty.array_domain()) + ")";
  auto it = names.find(ty.id());
  return it == names.end() ? ty.to_string() : it->second;
}

sort Encoder::record(const std::vector<sort> &fields, bool nullable) {
  string name = nullable ? "(Nullable" : "(Tuple";
  for (auto field : fields)
    name += " " + typeName(field);
  name += ")";
  if (types.count(name))
    return types.at(name);
  sort ty(c);
  if (nullable) {
    auto symbol = [&](const char *s) { return Z3_mk_string_symbol(c, s); };
    Z3_symbol val = symbol("nullable.val");
    Z3_sort field = fields.at(0);
    unsigned ref = 0;
    Z3_constructor constructors[] = {
        Z3_mk_constructor(c, symbol("nullable.null"),
                          symbol("nullable.is_null"), 0, nullptr, nullptr,
                          nullptr),
        Z3_mk_constructor(c, symbol("nullable.some"),
                          symbol("nullable.is_some"), 1, &val, &field, &ref)};
    ty = sort(c, Z3_mk_datatype(c, symbol(name.c_str()), 2, constructors));
    for (auto ctor : constructors)
      Z3_del_constructor(c, ctor);
  } else {
    std::vector<string> labels;
    for (unsigned i = 0; i < fields.size(); ++i)
      labels.push_back("col" + std::to_string(i));
    std::vector<const char *> ptrs;
    for (auto &s : labels)
      ptrs.push_back(s.c_str());
    func_decl_vector accessors(c);
    ty = c.tuple_sort(name.c_str(), fields.size(), ptrs.data(), fields.data(),
                      accessors)
             .range();
  }
  names.emplace(ty.id(), name);
  types.emplace(name, ty);
  return ty;
}

sort Encoder::type(const Node &n) {
  auto s = n.atom;
  if (s == "Int")
    return c.int_sort();
  if (s == "Bool")
    return c.bool_sort();
  if (s == "Real")
    return c.real_sort();
  if (s == "String")
    return c.string_sort();
  if (types.count(s))
    return types.at(s);
  if (n.head() == "Bag" && n.items.size() == 2)
    return c.array_sort(type(n[1]), c.int_sort());
  if (n.head() == "_" && n[1].atom == "BitVec")
    return c.bv_sort(number(n[2]));
  if (n.head() == "Nullable" && n.items.size() == 2)
    return record({type(n[1])}, true);
  if (n.head() == "Seq") {
    auto e = type(n[1]);
    return c.seq_sort(e);
  }
  if (n.head() == "Tuple" || n.head() == "Table" || s == "Table" ||
      s == "Tuple") {
    std::vector<sort> ts;
    for (size_t i = 1; i < n.items.size(); ++i)
      ts.push_back(type(n[i]));
    auto ty = record(ts);
    return n.head() == "Table" || s == "Table" ? c.array_sort(ty, c.int_sort())
                                               : ty;
  }
  throw std::invalid_argument("unknown sort " + n.str());
}

expr Encoder::tuple(const Args &args) {
  std::vector<sort> ts;
  for (auto x : args)
    ts.push_back(x.get_sort());
  return constructor(record(ts), 0)(args.size(), args.data());
}

Args Encoder::fields(expr e) {
  require(e.is_datatype() && typeName(e.get_sort()).find("(Tuple") == 0,
          "expected tuple");
  Args values;
  auto ty = e.get_sort();
  unsigned arity = constructor(ty, 0).arity();
  for (unsigned i = 0; i < arity; ++i)
    values.push_back(accessor(ty, 0, i)(e).simplify());
  return values;
}

expr Encoder::global(const string &name) {
  if (globals.count(name))
    return globals.at(name);
  require(declarations.count(name), "unknown symbol " + name);
  auto ty = declarations.at(name);
  expr value(c);
  if (definitions.count(name) && expanding.insert(name).second) {
    value = term(*definitions.at(name));
    expanding.erase(name);
    require(eq(ty, value.get_sort()), "definition sort mismatch: " + name);
  } else
    value = ty.is_array() ? t.variable(ty.array_domain()) : t.fresh(ty);
  return globals.emplace(name, value).first->second;
}

expr Encoder::body(const Node &params, const Node &value, const Args &args,
                   Env env) {
  require(params.items.size() == args.size(), "wrong function arity");
  for (size_t i = 0; i < args.size(); ++i) {
    require(eq(type(params[i][1]), args[i].get_sort()),
            "function argument sort mismatch");
    env.insert_or_assign(params[i][0].atom, args[i]);
  }
  return term(value, env);
}

expr Encoder::call(const Node &f, const Args &args, const Env &env) {
  if (f.head() == "lambda")
    return body(f[1], f[2], args, env);
  require(functions.count(f.atom), "unknown function " + f.str());
  auto &fun = functions.at(f.atom);
  require(fun.inputs.size() == args.size(), "wrong arity for " + f.atom);
  for (size_t i = 0; i < args.size(); ++i)
    require(eq(fun.inputs[i], args[i].get_sort()),
            "argument sort mismatch: " + f.atom);
  if (fun.body) {
    require(expanding.insert(f.atom).second, "recursive definition");
    auto result = body(*fun.params, *fun.body, args, {});
    expanding.erase(f.atom);
    require(eq(result.get_sort(), fun.output),
            "return sort mismatch: " + f.atom);
    return result;
  }
  require(!fun.output.is_array(),
          "uninterpreted bag-valued functions not supported");
  return (*fun.uf)(args.size(), args.data());
}

expr Encoder::term(const Node &n, const Env &env) {
  auto s = n.atom;
  if (!s.empty()) {
    if (env.count(s))
      return env.at(s);
    if (s == "true" || s == "false")
      return c.bool_val(s == "true");
    if (s == "tuple.unit")
      return tuple({});
    if (s.front() == '"') {
      string v;
      for (size_t i = 1; i + 1 < s.size(); ++i) {
        v += s[i];
        if (s[i] == '"')
          ++i;
      }
      return c.string_val(v);
    }
    if (s.rfind("#b", 0) == 0 || s.rfind("#x", 0) == 0) {
      auto width = s[1] == 'b' ? 1u : 4u;
      expr result = c.bv_val(0, (s.size() - 2) * width);
      for (size_t i = 2; i < s.size(); ++i)
        result = shl(result, int(width)) |
                 int(std::stoi(s.substr(i, 1), nullptr, 1 << width));
      return result.simplify();
    }
    if (std::isdigit(static_cast<unsigned char>(s[0]))) {
      require(s.find_first_not_of("0123456789.") == string::npos,
              "invalid number");
      return s.find('.') == string::npos ? c.int_val(s.c_str())
                                         : c.real_val(s.c_str());
    }
    return global(s);
  }
  require(!n.items.empty(), "empty term");
  string op = n.head();
  if (n[0].head() == "_")
    op = n[0][1].atom;
  auto eval = [&](size_t i) { return term(n[i], env); };
  auto arity = [&](size_t k) {
    require(n.items.size() == k + 1, "wrong arity for " + op);
  };
  if (op == "!")
    return eval(1);
  if (op == "as") {
    arity(2);
    auto ty = type(n[2]);
    if (n[1].atom == "bag.empty" && ty.is_array())
      return t.empty(ty.array_domain());
    if (n[1].atom == "nullable.null" && n[2].head() == "Nullable")
      return constructor(ty, 0)();
    throw std::invalid_argument("invalid ascription " + n.str());
  }
  if (op == "_" && n[1].atom.rfind("bv", 0) == 0)
    return c.bv_val(n[1].atom.substr(2).c_str(), number(n[2]));
  if (op == "let") {
    arity(2);
    Env local = env;
    for (auto &v : n[1].items)
      local.insert_or_assign(v[0].atom, term(v[1], env));
    return term(n[2], local);
  }

  if (op == "exists" || op == "forall") {
    Env local = env;
    expr_vector vars(c);
    for (auto &v : n[1].items) {
      auto ty = type(v[1]);
      require(!ty.is_array(), "quantified bag variables are not supported");
      auto x = t.fresh(ty);
      local.insert_or_assign(v[0].atom, x);
      vars.push_back(x);
    }
    auto before = t.solver.assertions().size();
    auto formula = term(n[2], local);
    require(t.solver.assertions().size() == before,
            "unsupported quantified bag operation");
    return op == "exists" ? exists(vars, formula) : forall(vars, formula);
  }
  if (op == "bag") {
    arity(2);
    return t.make(eval(1), eval(2));
  }
  if (op == "bag.count" || op == "bag.member") {
    arity(2);
    auto k = t.count(eval(1), eval(2));
    return op == "bag.count" ? k : k > 0;
  }
  if (op == "bag.choose") {
    arity(1);
    return t.choose(eval(1));
  }
  if (op == "bag.card") {
    arity(1);
    return t.card(eval(1));
  }
  if (op == "bag.setof") {
    arity(1);
    return t.setof(eval(1));
  }
  if (op == "bag.subbag") {
    arity(2);
    return t.subbag(eval(1), eval(2));
  }
  if (op == "bag.fold") {
    arity(3);
    return t.fold(eval(3), eval(2),
                  [&](expr x, expr y) { return call(n[1], {x, y}, env); });
  }
  if (op == "bag.partition") {
    arity(2);
    auto b = eval(2);
    // cvc5 only accepts partitions that reduce to constants.
    auto xs = t.keys(b);
    require(xs, "Term of kind bag.partition is not supported yet");
    for (auto x : *xs)
      require(t.count(x, b).is_numeral(),
              "Term of kind bag.partition is not supported yet");
    return t.partition(b, [&](expr x, expr y) {
      auto test = call(n[1], {x, y}, env).simplify();
      require(test.is_true() || test.is_false(),
              "Term of kind bag.partition is not supported yet");
      return test;
    });
  }

  if (op == "bag.map" || op == "bag.filter" || op == "bag.some" ||
      op == "bag.all") {
    arity(2);
    auto b = eval(2);
    auto f = [&](expr x) { return call(n[1], {x}, env); };
    if (op == "bag.map")
      return t.map(b, f);
    auto filtered = t.filter(b, f);
    if (op == "bag.filter")
      return filtered;
    if (op == "bag.all")
      return filtered == b;
    return filtered != t.empty(b.get_sort().array_domain());
  }
  static const std::map<string, Op> ops = {
      {"bag.union_disjoint", Op::Sum},
      {"bag.union_max", Op::Max},
      {"bag.inter_min", Op::Min},
      {"bag.difference_subtract", Op::Subtract},
      {"bag.difference_remove", Op::Remove}};
  if (ops.count(op)) {
    require(n.items.size() >= 3, "expected two bags");
    expr r(c);
    for (size_t i = 1; i < n.items.size(); ++i) {
      if (n[i].atom == "bag.empty" && !bool(r))
        continue;
      auto next = n[i].atom == "bag.empty"
                      ? t.empty(r.get_sort().array_domain())
                      : eval(i);
      if (!bool(r) && i > 1)
        r = t.empty(next.get_sort().array_domain());
      r = r ? t.combine(ops.at(op), r, next) : next;
    }
    require(bool(r), "cannot infer bag sort");
    return r;
  }
  if (op.rfind("table.", 0) == 0 || op.rfind("tuple.", 0) == 0)
    return table(op, n, env);
  Args args;
  for (size_t i = op == "nullable.lift" ? 2 : 1; i < n.items.size(); ++i)
    args.push_back(eval(i));
  if (functions.count(op) || n[0].head() == "lambda")
    return call(n[0], args, env);
  if (op == "tuple")
    return tuple(args);
  if (op == "nullable.some") {
    arity(1);
    return constructor(record({args[0].get_sort()}, true), 1)(args[0]);
  }
  if (op.rfind("nullable.", 0) == 0) {
    expr ok = c.bool_val(true);
    Args values;
    for (auto x : args) {
      auto ty = x.get_sort();
      require(ty.is_datatype() && typeName(ty).find("(Nullable") == 0,
              "expected Nullable");
      ok = ok && recognizer(ty, 1)(x);
      values.push_back(accessor(ty, 1, 0)(x));
    }
    if (op == "nullable.lift") {
      auto v = call(n[1], values, env);
      auto ty = record({v.get_sort()}, true);
      return ite(ok, constructor(ty, 1)(v), constructor(ty, 0)()).simplify();
    }
    arity(1);
    if (op == "nullable.is_some")
      return ok;
    if (op == "nullable.is_null")
      return !ok;
    if (op == "nullable.val")
      return values.at(0);
  }
  return scalar(op, args, n);
}

expr Encoder::table(const string &op, const Node &n, const Env &env) {
  std::vector<unsigned> indices;
  for (size_t i = 2; i < n[0].items.size(); ++i)
    indices.push_back(number(n[0][i]));
  auto project = [&](expr row) {
    auto xs = fields(row);
    Args projected;
    for (auto index : indices)
      projected.push_back(xs.at(index));
    return tuple(projected);
  };
  auto a = term(n[op == "table.aggr" ? 3 : 1], env);
  if (op == "tuple.select")
    return fields(a).at(indices.at(0));
  if (op == "tuple.project")
    return project(a);
  if (op == "table.project")
    return t.map(a, project);
  if (op == "table.product" || op == "table.join") {
    auto b = term(n[2], env);
    require(indices.size() % 2 == 0, "join needs pairs of indices");
    auto pair = [&](expr x, expr y) {
      auto xs = fields(x), ys = fields(y);
      xs.insert(xs.end(), ys.begin(), ys.end());
      return tuple(xs);
    };
    auto matches = [&](expr x, expr y) {
      auto xs = fields(x), ys = fields(y);
      auto test = c.bool_val(true);
      for (size_t i = 0; i < indices.size(); i += 2) {
        auto l = indices[i], r = indices[i + 1];
        require(l < xs.size() && r < ys.size(),
                "Index in operator of " + n.str() +
                    " is out of range for the type of its " +
                    (l >= xs.size() ? "first" : "second") + " argument");
        test = test && xs[l] == ys[r];
      }
      return test;
    };
    return t.product(a, b, pair, matches);
  }
  require(op == "table.group" || op == "table.aggr",
          "unsupported operator " + op);
  std::sort(indices.begin(), indices.end());
  string key = std::to_string(a.id());
  for (auto i : indices)
    key += ":" + std::to_string(i);
  if (!groups.count(key))
    groups.emplace(key, t.partition(a, [&](expr x, expr y) {
      return project(x) == project(y);
    }));
  auto parts = groups.at(key);
  if (op == "table.group")
    return parts;
  auto initial = term(n[2], env);
  return t.map(parts, [&](expr g) {
    return t.fold(g, initial,
                  [&](expr x, expr y) { return call(n[1], {x, y}, env); });
  });
}

expr Encoder::scalar(const string &op, const Args &a, const Node &n) {
  auto x = a.at(0);
  if ((op == "and" || op == "or") && a.size() == 1 && x.is_bool())
    return x;
  if (op == "ite" && a.size() == 3)
    return t.conditional(x, a[1], a[2]);
  if (op == "not" && a.size() == 1)
    return !x;
  if (op == "-" && a.size() == 1)
    return -x;
  if (op == "divisible")
    return mod(x, c.int_val(n[0][2].atom.c_str())) == 0;
  if (op == "to_real")
    return to_real(x);
  if (op == "str.from_int")
    return x.itos();
  if (op == "str.substr")
    return x.extract(a.at(1), a.at(2));
  if (op == "seq.unit")
    return x.unit();
  if (op == "seq.at")
    return x.at(a.at(1));
  if (op == "seq.contains" || op == "str.contains")
    return x.contains(a.at(1));
  if (op == "seq.update") {
    auto i = a.at(1), y = a.at(2), len = x.length();
    auto end = i + y.length();
    return ite(i < 0 || i >= len, x,
               concat(concat(x.extract(c.int_val(0), i),
                             y.extract(c.int_val(0), len - i)),
                      x.extract(end, len)));
  }
  if (op == "distinct") {
    expr_vector terms(c);
    for (auto arg : a)
      terms.push_back(arg);
    return distinct(terms);
  }
  require(a.size() >= 2, "unknown operator or wrong arity: " + op);

  if (op == "=>") {
    expr result = a.back();
    for (size_t i = a.size() - 1; i > 0; --i)
      result = implies(a[i - 1], result);
    return result;
  }
  if (op == "str.<")
    return expr(c, Z3_mk_str_lt(c, x, a[1]));
  auto test = c.bool_val(true);
  for (size_t i = 1; i < a.size(); ++i) {
    auto y = a[i];
    if (op == "=")
      test = test && a[i - 1] == y;
    else if (op == "<")
      test = test && a[i - 1] < y;
    else if (op == ">")
      test = test && a[i - 1] > y;
    else if (op == "<=")
      test = test && a[i - 1] <= y;
    else if (op == ">=")
      test = test && a[i - 1] >= y;
    else if (op == "and")
      x = x && y;
    else if (op == "or")
      x = x || y;
    else if (op == "xor")
      x = x ^ y;
    else if (op == "+" || op == "bvadd")
      x = x + y;
    else if (op == "-" || op == "bvsub")
      x = x - y;
    else if (op == "*" || op == "bvmul")
      x = x * y;
    else if (op == "div")
      x = x / y;
    else if (op == "/")
      x = (x.is_int() ? to_real(x) : x) / y;
    else if (op == "mod")
      x = mod(x, y);
    else if (op == "str.++")
      x = concat(x, y);
    else
      throw std::invalid_argument("unknown operator " + op);
  }
  return op == "=" || op == "<" || op == ">" || op == "<=" || op == ">=" ? test
                                                                         : x;
}

void Encoder::encode(const std::vector<const Node *> &commands,
                     const std::vector<const Node *> &queries) {
  for (auto command : commands) {
    auto &n = *command;
    auto op = n.head(), name = n[1].atom;
    if (op == "assert") {
      assertions.push_back(&n[1]);
      continue;
    }
    if (op == "check-sat-assuming") {
      for (auto &a : n[1].items)
        assertions.push_back(&a);
      continue;
    }
    if (op == "declare-sort") {
      require(number(n[2]) == 0, "expected a nullary sort");
      types.emplace(name, c.uninterpreted_sort(name.c_str()));
      continue;
    }
    if (op == "define-sort") {
      require(n[2].items.empty(), "expected a nullary sort");
      types.emplace(name, type(n[3]));
      continue;
    }
    require(!declarations.count(name) && !functions.count(name),
            "duplicate symbol " + name);
    std::vector<sort> inputs;
    auto result = &n[2];
    bool def = op == "define-fun";
    if (op == "declare-fun" || def) {
      for (auto &param : n[2].items)
        inputs.push_back(type(def ? param[1] : param));
      result = &n[3];
    } else
      require(op == "declare-const", "unsupported command " + op);
    if (result->head() == "->") {
      for (size_t i = 1; i + 1 < result->items.size(); ++i)
        inputs.push_back(type((*result)[i]));
      result = &result->items.back();
    }
    auto ty = type(*result);
    if (inputs.empty()) {
      declarations.emplace(name, ty);
      if (def)
        definitions.emplace(name, &n[4]);
    } else {
      Function f{inputs, ty};
      if (def) {
        f.params = &n[2];
        f.body = &n[4];
      } else
        f.uf = c.function(name.c_str(), inputs.size(), inputs.data(), ty);
      functions.emplace(name, f);
    }
  }

  // Inline top-level definitions before constructing support. Keep the
  // equalities too: a cyclic definition still constrains its free variable.
  std::set<const Node *> lambdaDefinitions;
  for (auto a : assertions) {
    if (a->head() != "=" || a->items.size() != 3)
      continue;
    auto name = (*a)[1].atom;
    auto &rhs = (*a)[2];
    if (declarations.count(name) && declarations.at(name).is_array())
      definitions.emplace(name, &rhs);
    if (functions.count(name) && rhs.head() == "lambda") {
      auto &f = functions.at(name);
      require(!f.body && rhs[1].items.size() == f.inputs.size(),
              "invalid lambda definition");
      f.params = &rhs[1];
      f.body = &rhs[2];
      lambdaDefinitions.insert(a);
    }
  }
  for (auto &d : declarations)
    global(d.first);
  for (auto a : assertions) {
    if (lambdaDefinitions.count(a))
      continue;
    auto formula = term(*a);
    require(formula.is_bool(), "expected Boolean assertion");
    t.solver.add(formula.simplify());
  }
  // A queried choice must already satisfy its membership constraint when
  // Z3 constructs the model.
  if (t.limit)
    for (auto query : queries)
      if (query->head() == "get-value")
        for (auto &arg : (*query)[1].items)
          requested.emplace(&arg, term(arg));
}

string Encoder::show(expr e, const model &m) {
  auto ty = e.get_sort();
  if (e.is_array()) {
    auto keys = t.keys(e);
    require(keys, "missing bag support");
    string result;
    std::vector<expr> seen;
    for (auto x : *keys) {
      if (std::any_of(seen.begin(), seen.end(),
                      [&](expr y) { return m.eval(x == y, true).is_true(); }))
        continue;
      seen.push_back(x);
      auto count = m.eval(t.count(x, e), true);
      if (count.to_string() == "0")
        continue;
      string row = "(bag " + show(x, m) + " " + count.to_string() + ")";
      result = result.empty()
                   ? row
                   : "(bag.union_disjoint " + row + " " + result + ")";
    }
    return result.empty() ? "(as bag.empty " + typeName(ty) + ")" : result;
  }
  if (ty.is_datatype()) {
    if (Z3_get_datatype_sort_num_constructors(c, ty) == 2) {
      if (m.eval(recognizer(ty, 0)(e), true).is_true())
        return "(as nullable.null " + typeName(ty) + ")";
      return "(nullable.some " + show(accessor(ty, 1, 0)(e), m) + ")";
    }
    string r = "(tuple";
    for (auto field : fields(e))
      r += " " + show(field, m);
    return r == "(tuple" ? "tuple.unit" : r + ")";
  }
  return m.eval(e, true).to_string();
}

void Encoder::query(const Node &n, const model &m, std::ostream &out) {
  out << "(";
  if (n.head() == "get-value") {
    bool first = true;
    for (auto &arg : n[1].items) {
      auto value = show(requested.at(&arg), m);
      if (!first)
        out << " ";
      out << "(" << arg.str() << " " << value << ")";
      first = false;
    }
  } else {
    for (auto &decl : declarations)
      out << "\n(define-fun " << decl.first << " () " << typeName(decl.second)
          << " " << show(global(decl.first), m) << ")";
    out << "\n";
  }
  out << ")\n";
}
} // namespace

int runSmt2(std::istream &in, std::ostream &out, Options options) try {
  std::vector<Node> script;
  while (skip(in) != EOF) {
    script.push_back(read(in));
    if (script.back().head() == "exit")
      break;
  }
  std::vector<const Node *> commands;
  std::vector<size_t> scopes;
  auto initial = options;
  for (size_t i = 0; i < script.size(); ++i) {
    auto &n = script[i];
    auto op = n.head();
    if (op == "exit")
      break;
    if (op == "set-logic" || op == "set-info")
      continue;
    if (op == "set-option") {
      if (n[1].atom == ":produce-models")
        options.produceModels = n[2].atom == "true";
      if (n[1].atom == ":tlimit-per")
        options.timeoutMs = number(n[2]);
      continue;
    }
    if (op == "push" || op == "pop") {
      unsigned levels = n.items.size() == 1 ? 1 : number(n[1]);
      if (op == "push")
        scopes.insert(scopes.end(), levels, commands.size());
      else if (levels) {
        require(levels <= scopes.size(), "pop underflow");
        commands.resize(scopes[scopes.size() - levels]);
        scopes.resize(scopes.size() - levels);
      }
      continue;
    }
    if (op == "reset" || op == "reset-assertions") {
      scopes.clear();
      if (op == "reset") {
        commands.clear();
        options = initial;
      } else
        commands.erase(
            std::remove_if(commands.begin(), commands.end(),
                           [](auto p) { return p->head() == "assert"; }),
            commands.end());
      continue;
    }

    if (op == "check-sat" || op == "check-sat-assuming") {
      if (op == "check-sat-assuming")
        commands.push_back(&n);
      std::vector<const Node *> queries;
      while (i + 1 < script.size() && (script[i + 1].head() == "get-model" ||
                                       script[i + 1].head() == "get-value"))
        queries.push_back(&script[++i]);
      z3::context context;
      std::unique_ptr<Encoder> encoder;
      auto result = solve(
          context,
          [&](BagTheory &t) {
            encoder = std::make_unique<Encoder>(t);
            encoder->encode(commands, queries);
          },
          [&](BagTheory &, const z3::model &m) {
            out << "sat\n";
            require(options.produceModels || queries.empty(),
                    "model generation disabled");
            for (auto query : queries)
              encoder->query(*query, m, out);
          },
          options);
      if (result != z3::sat) {
        out << result << "\n";
        require(queries.empty(), "no model available");
      }
      if (op == "check-sat-assuming")
        commands.pop_back();
      continue;
    }
    require(op == "assert" || op == "define-fun" || op == "declare-const" ||
                op == "declare-fun" || op == "declare-sort" ||
                op == "define-sort",
            "unexpected command " + op);
    commands.push_back(&n);
  }
  return 0;
} catch (const std::exception &e) {
  out << "(error \"Parse Error: " << e.what() << "\")\n";
  return 1;
}
} // namespace lotus::bags
