//===----------------------------------------------------------------------===//
/// @file SExpr.h
/// @brief S-Expression parser and representation
///
/// This file provides utilities for parsing and representing S-expressions,
/// a notation for nested list data commonly used in Lisp family languages.
///
///===----------------------------------------------------------------------===//

#pragma once

#include <cassert>
#include <initializer_list>
#include <istream>
#include <ostream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

/// @brief S-Expression representation
///
/// This class represents an S-expression, which can be a token (symbol),
/// an integer, or a nested list of S-expressions.
///
/// @par Example:
/// @code
/// SExpr expr("(a b (c d))");
/// @endcode
class SExpr final {
public:
  /// @brief Default constructor creates an empty list
  SExpr() : SExpr(List{}) {}

  /// @brief Construct from integer
  /// @param i The integer value
  SExpr(int i) : SExpr(Int{i}) {}

  /// @brief Construct from C string
  /// @param s The string value
  SExpr(const char *s) : SExpr(Token{s}) {}

  /// @brief Construct from string
  /// @param s The string value
  SExpr(std::string s) : SExpr(Token{std::move(s)}) {}

  /// @brief Construct from vector of S-expressions
  /// @param l The list of S-expressions
  SExpr(std::vector<SExpr> l) : SExpr(List{std::move(l)}) {}

  /// @brief Construct from initializer list
  /// @param l The initializer list
  SExpr(std::initializer_list<SExpr> l) : SExpr(List{l}) {}

  /// @brief Enumeration of S-expression kinds
  enum Kind : int {
    TOKEN, ///< Token (symbol) type
    INT,   ///< Integer type
    LIST,  ///< List type
  };

  /// @brief Token variant representing a symbol
  class Token {
  public:
    std::string name; ///< The token string
  };

  /// @brief Integer variant
  class Int {
  public:
    int value; ///< The integer value
  };

  /// @brief List variant
  class List {
  public:
    std::vector<SExpr> elems; ///< List elements
  };

  /// @brief Get the kind of this S-expression
  /// @return The Kind (TOKEN, INT, or LIST)
  Kind kind() const { return static_cast<Kind>(m_value.index()); }

  /// @brief Get the token value
  /// @return Const reference to the token
  /// @pre kind() == TOKEN
  const Token &token() const {
    assert(kind() == TOKEN);
    return std::get<TOKEN>(m_value);
  }

  /// @brief Get the integer value
  /// @return Const reference to the integer
  /// @pre kind() == INT
  const Int &num() const {
    assert(kind() == INT);
    return std::get<INT>(m_value);
  }

  /// @brief Get the list value (non-const)
  /// @return Reference to the list
  /// @pre kind() == LIST
  List &list() {
    assert(kind() == LIST);
    return std::get<LIST>(m_value);
  }

  /// @brief Get the list value (const)
  /// @return Const reference to the list
  /// @pre kind() == LIST
  const List &list() const {
    assert(kind() == LIST);
    return std::get<LIST>(m_value);
  }

private:
  explicit SExpr(Token token) : m_value(std::move(token)) {}
  explicit SExpr(Int num) : m_value(num) {}
  explicit SExpr(List list) : m_value(std::move(list)) {}

  std::variant<Token, Int, List> m_value;
};

/// @brief Parse an S-expression from a stream
/// @param is The input stream
/// @param sexp The S-expression to populate
/// @return Reference to the input stream
std::istream &operator>>(std::istream &is, SExpr &sexp);

/// @brief Write an S-expression to a stream
/// @param os The output stream
/// @param sexp The S-expression to write
/// @return Reference to the output stream
std::ostream &operator<<(std::ostream &os, const SExpr &sexp);

