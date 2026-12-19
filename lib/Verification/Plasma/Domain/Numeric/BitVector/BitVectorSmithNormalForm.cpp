//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorSmithNormalForm.cpp ---===//
//
// Out-of-line implementation of modular Smith Normal Form and Howell Normal
// Form over Z/(2^w).
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSmithNormalForm.h"

namespace lotus {
namespace plasma {

MixedModularSmithResult ModularSmithNormalForm::computeMixed(
    const std::vector<ModularEquationSystem> &systems) {
  MixedModularSmithResult result;
  for (const auto &system : systems) {
    auto normal = compute(system);
    result.consistent &= normal.consistent;
    result.perWidth[system.width] = std::move(normal);
  }
  return result;
}

uint64_t ModularSmithNormalForm::mask(unsigned width) {
  return width >= 64 ? ~uint64_t{0}
                     : (width == 0 ? 0 : ((uint64_t{1} << width) - 1));
}

unsigned ModularSmithNormalForm::valuation(uint64_t value, unsigned width) {
  value &= mask(width);
  if (!value)
    return width;
  unsigned v = 0;
  while (v < width && !(value & 1u)) {
    value >>= 1;
    ++v;
  }
  return v;
}

uint64_t ModularSmithNormalForm::inverseOdd(uint64_t value, unsigned width) {
  const uint64_t m = mask(width);
  uint64_t x = 1;
  for (unsigned i = 0; i < 7; ++i)
    x = (x * (uint64_t{2} - value * x)) & m;
  return x & m;
}

ModularSmithResult
ModularSmithNormalForm::compute(const ModularEquationSystem &input) {
  ModularSmithResult result;
  result.diagonal = input;
  const unsigned w = input.width;
  if (!w || w > 64)
    return result;
  const uint64_t m = mask(w);
  const std::size_t rows = result.diagonal.coefficients.size();
  std::size_t cols = 0;
  for (const auto &row : result.diagonal.coefficients)
    cols = std::max(cols, row.size());
  if (result.diagonal.constants.size() < rows)
    result.diagonal.constants.resize(rows, 0);
  for (auto &row : result.diagonal.coefficients) {
    if (row.size() < cols)
      row.resize(cols, 0);
    for (auto &entry : row)
      entry &= m;
  }
  for (auto &constant : result.diagonal.constants)
    constant &= m;

  std::vector<std::vector<uint64_t>> rowTransform(
      rows, std::vector<uint64_t>(rows, 0));
  std::vector<std::vector<uint64_t>> columnTransform(
      cols, std::vector<uint64_t>(cols, 0));
  for (std::size_t i = 0; i < rows; ++i)
    rowTransform[i][i] = 1;
  for (std::size_t i = 0; i < cols; ++i)
    columnTransform[i][i] = 1;

  auto swapRows = [&](std::size_t a, std::size_t b) {
    if (a == b)
      return;
    std::swap(result.diagonal.coefficients[a], result.diagonal.coefficients[b]);
    std::swap(result.diagonal.constants[a], result.diagonal.constants[b]);
    std::swap(rowTransform[a], rowTransform[b]);
  };
  // Right-multiplying A by elementary column operations updates columns of V
  // so that U * A * V = D holds identically.
  auto swapColumns = [&](std::size_t a, std::size_t b) {
    if (a == b)
      return;
    for (std::size_t i = 0; i < rows; ++i)
      std::swap(result.diagonal.coefficients[i][a],
                result.diagonal.coefficients[i][b]);
    for (std::size_t i = 0; i < cols; ++i)
      std::swap(columnTransform[i][a], columnTransform[i][b]);
  };
  auto scaleRow = [&](std::size_t row, uint64_t factor) {
    for (std::size_t j = 0; j < cols; ++j)
      result.diagonal.coefficients[row][j] =
          (result.diagonal.coefficients[row][j] * factor) & m;
    result.diagonal.constants[row] =
        (result.diagonal.constants[row] * factor) & m;
    for (auto &entry : rowTransform[row])
      entry = (entry * factor) & m;
  };
  auto addRow = [&](std::size_t dst, std::size_t src, uint64_t factor) {
    for (std::size_t j = 0; j < cols; ++j)
      result.diagonal.coefficients[dst][j] =
          (result.diagonal.coefficients[dst][j] +
           factor * result.diagonal.coefficients[src][j]) &
          m;
    result.diagonal.constants[dst] = (result.diagonal.constants[dst] +
                                      factor * result.diagonal.constants[src]) &
                                     m;
    for (std::size_t j = 0; j < rows; ++j)
      rowTransform[dst][j] =
          (rowTransform[dst][j] + factor * rowTransform[src][j]) & m;
  };
  auto addColumn = [&](std::size_t dst, std::size_t src, uint64_t factor) {
    for (std::size_t i = 0; i < rows; ++i)
      result.diagonal.coefficients[i][dst] =
          (result.diagonal.coefficients[i][dst] +
           factor * result.diagonal.coefficients[i][src]) &
          m;
    for (std::size_t i = 0; i < cols; ++i)
      columnTransform[i][dst] =
          (columnTransform[i][dst] + factor * columnTransform[i][src]) & m;
  };

  const std::size_t limit = std::min(rows, cols);
  for (std::size_t pivot = 0; pivot < limit; ++pivot) {
    std::size_t bestRow = rows, bestCol = cols;
    unsigned bestValuation = w;
    for (std::size_t i = pivot; i < rows; ++i)
      for (std::size_t j = pivot; j < cols; ++j) {
        const unsigned v = valuation(result.diagonal.coefficients[i][j], w);
        if (v < bestValuation) {
          bestValuation = v;
          bestRow = i;
          bestCol = j;
        }
      }
    if (bestRow == rows)
      break;
    swapRows(pivot, bestRow);
    swapColumns(pivot, bestCol);
    const uint64_t pivotValue = result.diagonal.coefficients[pivot][pivot];
    const unsigned pivotValuation = valuation(pivotValue, w);
    const uint64_t oddPart = pivotValue >> pivotValuation;
    scaleRow(pivot, inverseOdd(oddPart, w));
    const uint64_t pivotUnit = result.diagonal.coefficients[pivot][pivot];
    const unsigned v = valuation(pivotUnit, w);
    result.invariantValuations.push_back(v);
    result.invariantFactors.push_back(uint64_t{1} << v);

    for (std::size_t i = pivot + 1; i < rows; ++i) {
      const uint64_t entry = result.diagonal.coefficients[i][pivot];
      if (!entry)
        continue;
      addRow(i, pivot, (uint64_t{0} - (entry >> v)) & m);
    }
    for (std::size_t j = pivot + 1; j < cols; ++j) {
      const uint64_t entry = result.diagonal.coefficients[pivot][j];
      if (!entry)
        continue;
      addColumn(j, pivot, (uint64_t{0} - (entry >> v)) & m);
    }
  }

  result.rowNormalForm = input;
  result.rowNormalForm.constants.assign(rows, 0);
  result.rowNormalForm.coefficients.assign(rows,
                                           std::vector<uint64_t>(cols, 0));
  for (std::size_t i = 0; i < rows; ++i) {
    for (std::size_t j = 0; j < rows; ++j) {
      const uint64_t cIn =
          j < input.constants.size() ? (input.constants[j] & m) : 0;
      result.rowNormalForm.constants[i] =
          (result.rowNormalForm.constants[i] + rowTransform[i][j] * cIn) & m;
      for (std::size_t k = 0; k < cols; ++k) {
        const uint64_t aIn =
            k < input.coefficients[j].size() ? (input.coefficients[j][k] & m)
                                             : 0;
        result.rowNormalForm.coefficients[i][k] =
            (result.rowNormalForm.coefficients[i][k] +
             rowTransform[i][j] * aIn) &
            m;
      }
    }
  }

  // Consistency of D * y + c' = 0 (mod 2^w):
  //   - For i < rank: 2^(v_i) * y_i + c'_i = 0 (mod 2^w) has a solution iff
  //     2^(v_i) | c'_i.
  //   - For i >= rank: 0 + c'_i = 0 (mod 2^w) requires c'_i = 0.
  const std::size_t rank = result.invariantValuations.size();
  for (std::size_t i = 0; i < rank; ++i) {
    const unsigned v = result.invariantValuations[i];
    if (v > 0) {
      const uint64_t divMask = (uint64_t{1} << v) - 1;
      if ((result.diagonal.constants[i] & divMask) != 0) {
        result.consistent = false;
        break;
      }
    }
  }
  if (result.consistent) {
    for (std::size_t i = rank; i < rows; ++i) {
      if (result.diagonal.constants[i] != 0) {
        result.consistent = false;
        break;
      }
    }
  }
  result.rowTransform = std::move(rowTransform);
  result.columnTransform = std::move(columnTransform);
  return result;
}

std::vector<std::vector<uint64_t>>
ModularHowellForm::howellizeMatrix(unsigned width,
                                   std::vector<std::vector<uint64_t>> rows) {
  if (!width || width > 64 || rows.empty())
    return {};
  const uint64_t m = ModularSmithNormalForm::mask(width);
  std::size_t numCols = 0;
  for (const auto &row : rows)
    numCols = std::max(numCols, row.size());
  if (numCols == 0)
    return {};
  for (auto &row : rows) {
    if (row.size() < numCols)
      row.resize(numCols, 0);
    for (auto &entry : row)
      entry &= m;
  }

  std::size_t piv = 0;
  std::vector<std::size_t> leadCol;
  std::vector<unsigned> leadVal;
  for (std::size_t col = 0; col < numCols; ++col) {
    std::size_t bestRow = rows.size();
    unsigned bestVal = width;
    for (std::size_t i = piv; i < rows.size(); ++i) {
      const uint64_t entry = rows[i][col];
      if (!entry)
        continue;
      const unsigned v = ModularSmithNormalForm::valuation(entry, width);
      if (v < bestVal) {
        bestVal = v;
        bestRow = i;
        if (v == 0)
          break;
      }
    }
    if (bestRow == rows.size())
      continue;
    if (bestRow != piv)
      std::swap(rows[piv], rows[bestRow]);

    // Scale pivot row by the inverse of its odd unit so rows[piv][col] = 2^v.
    const uint64_t oddPart = rows[piv][col] >> bestVal;
    const uint64_t inv = ModularSmithNormalForm::inverseOdd(oddPart, width);
    if (inv != 1) {
      for (std::size_t c = col; c < numCols; ++c)
        rows[piv][c] = (rows[piv][c] * inv) & m;
    }

    // Eliminate column `col` in all rows below `piv`.
    for (std::size_t i = piv + 1; i < rows.size(); ++i) {
      const uint64_t entry = rows[i][col];
      if (!entry)
        continue;
      const uint64_t q = entry >> bestVal;
      for (std::size_t c = col; c < numCols; ++c)
        rows[i][c] = (rows[i][c] - q * rows[piv][c]) & m;
    }

    // Howell property closure: when leading entry is 2^v with v > 0, add
    // 2^(width - v) * row[piv] (which annihilates column `col` mod 2^width) if
    // it has any nonzero tail entries.
    if (bestVal > 0) {
      const unsigned shift = width - bestVal; // 1 <= shift <= 63
      const uint64_t factor = uint64_t{1} << shift;
      std::vector<uint64_t> consequence(numCols, 0);
      bool nonZero = false;
      for (std::size_t c = col + 1; c < numCols; ++c) {
        const uint64_t val = (rows[piv][c] * factor) & m;
        consequence[c] = val;
        nonZero |= (val != 0);
      }
      if (nonZero)
        rows.push_back(std::move(consequence));
    }

    leadCol.push_back(col);
    leadVal.push_back(bestVal);
    ++piv;
  }

  rows.resize(piv);

  // Back-reduce entries strictly above each pivot left-to-right so
  // 0 <= rows[i][j_p] < 2^v_p holds simultaneously for every pivot p:
  // since rows[p] vanishes in all columns < leadCol[p], advancing p from 1 to
  // piv - 1 guarantees previously reduced columns are never dirtied.
  for (std::size_t p = 1; p < piv; ++p) {
    const std::size_t col = leadCol[p];
    const unsigned v = leadVal[p];
    for (std::size_t i = 0; i < p; ++i) {
      const uint64_t entry = rows[i][col];
      const uint64_t q = entry >> v;
      if (!q)
        continue;
      for (std::size_t c = col; c < numCols; ++c)
        rows[i][c] = (rows[i][c] - q * rows[p][c]) & m;
    }
  }
  return rows;
}

namespace {

ModularHowellResult
fromAugmentedHowell(unsigned width, std::size_t numVars,
                    const std::vector<std::vector<uint64_t>> &augmented) {
  ModularHowellResult result;
  result.width = width;
  result.numVars = numVars;
  result.normalForm.width = width;
  if (!width || width > 64)
    return result;

  for (const auto &row : augmented) {
    std::size_t lead = row.size();
    for (std::size_t c = 0; c < row.size(); ++c) {
      if (row[c] != 0) {
        lead = c;
        break;
      }
    }
    if (lead == row.size())
      continue;
    if (lead == numVars) {
      // [0, ..., 0 | c] with c != 0 (mod 2^width): unsatisfiable.
      result.consistent = false;
      result.normalForm.coefficients.clear();
      result.normalForm.constants.clear();
      result.leadingColumns.clear();
      result.leadingValuations.clear();
      return result;
    }
    result.leadingColumns.push_back(lead);
    result.leadingValuations.push_back(
        ModularSmithNormalForm::valuation(row[lead], width));
    result.normalForm.coefficients.emplace_back(row.begin(),
                                                row.begin() + numVars);
    result.normalForm.constants.push_back(row[numVars]);
  }
  return result;
}

} // namespace

ModularHowellResult
ModularHowellForm::compute(const ModularEquationSystem &input) {
  ModularHowellResult result;
  result.width = input.width;
  result.normalForm.width = input.width;
  if (!input.width || input.width > 64)
    return result;
  const std::size_t numRows = input.coefficients.size();
  std::size_t numVars = 0;
  for (const auto &row : input.coefficients)
    numVars = std::max(numVars, row.size());
  result.numVars = numVars;
  if (numRows == 0) {
    // Even with zero variable rows, check if any stray nonzero constants exist.
    const uint64_t m = ModularSmithNormalForm::mask(input.width);
    for (uint64_t c : input.constants) {
      if ((c & m) != 0) {
        result.consistent = false;
        break;
      }
    }
    return result;
  }

  std::vector<std::vector<uint64_t>> augmented(
      numRows, std::vector<uint64_t>(numVars + 1, 0));
  for (std::size_t r = 0; r < numRows; ++r) {
    for (std::size_t c = 0; c < numVars && c < input.coefficients[r].size();
         ++c)
      augmented[r][c] = input.coefficients[r][c];
    if (r < input.constants.size())
      augmented[r][numVars] = input.constants[r];
  }
  auto reduced = howellizeMatrix(input.width, std::move(augmented));
  return fromAugmentedHowell(input.width, numVars, reduced);
}

bool ModularHowellForm::implies(const ModularHowellResult &system,
                                const std::vector<uint64_t> &coeffs,
                                uint64_t constant) {
  if (!system.consistent)
    return true;
  const unsigned w = system.width;
  if (!w || w > 64)
    return false;
  const uint64_t m = ModularSmithNormalForm::mask(w);
  const std::size_t n = system.numVars;
  if (coeffs.size() != n)
    return false;

  std::vector<uint64_t> rem(n + 1, 0);
  for (std::size_t c = 0; c < n; ++c)
    rem[c] = coeffs[c] & m;
  rem[n] = constant & m;

  const std::size_t numRows = system.normalForm.coefficients.size();
  std::size_t p = 0;
  for (std::size_t col = 0; col <= n; ++col) {
    while (p < numRows && system.leadingColumns[p] < col)
      ++p;
    if (rem[col] == 0)
      continue;
    if (p >= numRows || system.leadingColumns[p] != col)
      return false;
    const unsigned v = system.leadingValuations[p];
    if (ModularSmithNormalForm::valuation(rem[col], w) < v)
      return false;
    const uint64_t q = rem[col] >> v;
    for (std::size_t c = col; c < n; ++c)
      rem[c] = (rem[c] - q * system.normalForm.coefficients[p][c]) & m;
    rem[n] = (rem[n] - q * system.normalForm.constants[p]) & m;
  }
  return true;
}

ModularHowellResult ModularHowellForm::join(const ModularHowellResult &lhs,
                                            const ModularHowellResult &rhs) {
  if (!lhs.consistent)
    return rhs;
  if (!rhs.consistent)
    return lhs;
  ModularHowellResult empty;
  empty.width = lhs.width;
  empty.numVars = lhs.numVars;
  empty.normalForm.width = lhs.width;
  if (lhs.width != rhs.width || lhs.numVars != rhs.numVars || !lhs.width ||
      lhs.width > 64)
    return empty;
  const std::size_t r1 = lhs.normalForm.coefficients.size();
  const std::size_t r2 = rhs.normalForm.coefficients.size();
  if (r1 == 0 || r2 == 0)
    return empty;

  const std::size_t n = lhs.numVars;
  const std::size_t stride = n + 1;
  // Block matrix B = [ H1  H1 ]
  //                  [ H2   0 ]
  // Rows of Howell(B) whose first `stride` entries vanish form the exact
  // canonical Howell basis of rowspace(H1) ∩ rowspace(H2).
  std::vector<std::vector<uint64_t>> block(
      r1 + r2, std::vector<uint64_t>(2 * stride, 0));
  for (std::size_t i = 0; i < r1; ++i) {
    for (std::size_t c = 0; c < n; ++c) {
      block[i][c] = lhs.normalForm.coefficients[i][c];
      block[i][stride + c] = lhs.normalForm.coefficients[i][c];
    }
    block[i][n] = lhs.normalForm.constants[i];
    block[i][stride + n] = lhs.normalForm.constants[i];
  }
  for (std::size_t i = 0; i < r2; ++i) {
    for (std::size_t c = 0; c < n; ++c)
      block[r1 + i][c] = rhs.normalForm.coefficients[i][c];
    block[r1 + i][n] = rhs.normalForm.constants[i];
  }

  auto reduced = howellizeMatrix(lhs.width, std::move(block));
  std::vector<std::vector<uint64_t>> projected;
  for (const auto &row : reduced) {
    bool prefixZero = true;
    for (std::size_t c = 0; c < stride; ++c) {
      if (row[c] != 0) {
        prefixZero = false;
        break;
      }
    }
    if (prefixZero)
      projected.emplace_back(row.begin() + stride, row.end());
  }
  return fromAugmentedHowell(lhs.width, n, projected);
}

ModularHowellResult
ModularHowellForm::projectPrefix(const ModularEquationSystem &input,
                                 std::size_t numEliminate) {
  ModularHowellResult full = compute(input);
  if (!full.consistent) {
    full.numVars =
        full.numVars > numEliminate ? full.numVars - numEliminate : 0;
    return full;
  }
  if (numEliminate == 0)
    return full;
  const std::size_t keepVars =
      full.numVars > numEliminate ? full.numVars - numEliminate : 0;
  std::vector<std::vector<uint64_t>> kept;
  for (std::size_t i = 0; i < full.normalForm.coefficients.size(); ++i) {
    if (full.leadingColumns[i] < numEliminate)
      continue;
    std::vector<uint64_t> row(keepVars + 1, 0);
    for (std::size_t c = 0; c < keepVars; ++c)
      row[c] = full.normalForm.coefficients[i][numEliminate + c];
    row[keepVars] = full.normalForm.constants[i];
    kept.push_back(std::move(row));
  }
  return fromAugmentedHowell(full.width, keepVars, kept);
}

} // namespace plasma
} // namespace lotus
