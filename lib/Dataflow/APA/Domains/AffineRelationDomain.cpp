#include "Dataflow/APA/Domains/AffineRelationDomain.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <unordered_set>

#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/raw_ostream.h>

namespace elimination {

thread_local AffineRelationVocabulary AffineRelationDomain::Vocabulary{};
thread_local bool AffineRelationDomain::HasVocabulary = false;
thread_local unsigned AffineRelationDomain::ConfiguredBitWidth = 64;

namespace {

using Row = std::vector<llvm::APInt>;
using Matrix = std::vector<Row>;

struct SparseMatrixKey {
  unsigned width = 0;
  std::uint32_t rows = 0;
  std::uint32_t cols = 0;
  std::size_t hash = 0;
  std::vector<std::uint64_t> words;

  friend bool operator==(const SparseMatrixKey &a, const SparseMatrixKey &b) {
    return a.hash == b.hash && a.width == b.width && a.rows == b.rows &&
           a.cols == b.cols && a.words == b.words;
  }
};

struct SparseMatrixKeyHash {
  std::size_t operator()(const SparseMatrixKey &k) const noexcept {
    return k.hash;
  }
};

struct CompositionKey {
  SparseMatrixKey outer;
  SparseMatrixKey inner;
  std::size_t hash = 0;

  friend bool operator==(const CompositionKey &a, const CompositionKey &b) {
    return a.hash == b.hash && a.outer == b.outer && a.inner == b.inner;
  }
};

struct CompositionKeyHash {
  std::size_t operator()(const CompositionKey &k) const noexcept {
    return k.hash;
  }
};

struct SparseRow {
  int lead = -1;
  std::vector<std::pair<std::uint32_t, std::uint64_t>> entries;
};

enum class VarRole : std::uint8_t { Active = 0, InertZero = 1, InertId = 2 };

} // namespace

namespace detail {
struct AffineSparseMeta {
  unsigned bitWidth = 0;
  std::size_t numRows = 0;
  std::size_t numCols = 0;
  unsigned vars = 0;
  bool isHowell = false;
  bool isBottom = false;
  SparseMatrixKey key;
  std::vector<SparseRow> rows;
  std::vector<VarRole> varRoles;
  std::vector<std::tuple<std::size_t, std::size_t, std::uint64_t>> samples;
};
} // namespace detail

namespace {

thread_local std::size_t cacheCapacity = 128;
thread_local AffineCacheStatistics cacheStats;
thread_local std::unordered_map<SparseMatrixKey, Matrix, SparseMatrixKeyHash>
    normalizationCache;
thread_local std::unordered_map<CompositionKey, AffineRelationComponent,
                                CompositionKeyHash>
    compositionCache;
thread_local unsigned cachedIdentityWidth = 0;
thread_local AffineRelationComponent cachedIdentityComponent;
thread_local std::vector<unsigned> cachedProjectDropCols;
thread_local bool cachedHasProjectDropCols = false;

std::uint64_t mixHash64(std::uint64_t seed, std::uint64_t v) noexcept {
  seed ^= v + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
  return seed;
}

SparseMatrixKey makeSparseKey(const Matrix &rows, unsigned width) {
  SparseMatrixKey key;
  key.width = width;
  key.rows = static_cast<std::uint32_t>(rows.size());
  key.cols = rows.empty() ? 0u : static_cast<std::uint32_t>(rows.front().size());
  std::uint64_t h = mixHash64(width, key.rows);
  h = mixHash64(h, key.cols);

  const bool singleWord = width <= 64;
  for (std::uint32_t r = 0; r < key.rows; ++r) {
    const Row &row = rows[r];
    if (row.size() != key.cols) {
      const std::uint64_t tag = (std::uint64_t{r} << 32) | 0xFFFFFFFFULL;
      key.words.push_back(tag);
      key.words.push_back(row.size());
      h = mixHash64(h, tag);
      h = mixHash64(h, row.size());
    }
    for (std::uint32_t c = 0; c < row.size(); ++c) {
      const llvm::APInt &entry = row[c];
      if (singleWord && entry.getBitWidth() <= 64) {
        const std::uint64_t v = entry.getZExtValue();
        if (v == 0)
          continue;
        const std::uint64_t pos = (std::uint64_t{r} << 32) | c;
        key.words.push_back(pos);
        key.words.push_back(v);
        h = mixHash64(h, pos);
        h = mixHash64(h, v);
      } else if (!entry.isZero()) {
        const std::uint64_t pos = (std::uint64_t{r} << 32) | c;
        const unsigned nw = entry.getNumWords();
        const std::uint64_t hdr = (std::uint64_t{nw} << 32) | entry.getBitWidth();
        key.words.push_back(pos);
        key.words.push_back(hdr);
        h = mixHash64(h, pos);
        h = mixHash64(h, hdr);
        for (unsigned i = 0; i < nw; ++i) {
          const std::uint64_t w = entry.getRawData()[i];
          key.words.push_back(w);
          h = mixHash64(h, w);
        }
      }
    }
  }
  key.hash = static_cast<std::size_t>(h);
  return key;
}

unsigned numVarsFor(unsigned bitWidth) {
  auto *vocab = AffineRelationDomain::getVocabulary();
  return (!vocab || bitWidth != AffineRelationDomain::componentBitWidth())
             ? 0u
             : static_cast<unsigned>(vocab->values.size());
}

std::uint64_t maskForBitWidth(unsigned bitWidth) noexcept {
  return bitWidth >= 64 ? ~std::uint64_t{0}
                        : ((std::uint64_t{1} << bitWidth) - 1);
}

unsigned rankOf64(std::uint64_t v, unsigned bitWidth) noexcept {
  return v == 0 ? bitWidth : static_cast<unsigned>(__builtin_ctzll(v));
}

std::uint64_t oddInverse64(std::uint64_t odd, std::uint64_t mask) noexcept {
  std::uint64_t inv = 1;
  inv *= (2 - odd * inv);
  inv *= (2 - odd * inv);
  inv *= (2 - odd * inv);
  inv *= (2 - odd * inv);
  inv *= (2 - odd * inv);
  inv *= (2 - odd * inv);
  return inv & mask;
}

struct FlatMatrix {
  unsigned bitWidth = 0;
  std::uint64_t mask = 0;
  std::size_t numRows = 0;
  std::size_t numCols = 0;
  std::vector<std::uint64_t> data;

  FlatMatrix() = default;
  FlatMatrix(unsigned bw, std::size_t r, std::size_t c)
      : bitWidth(bw), mask(maskForBitWidth(bw)), numRows(r), numCols(c),
        data(r * c, 0) {}

  std::uint64_t *rowPtr(std::size_t r) noexcept {
    return data.data() + r * numCols;
  }
  const std::uint64_t *rowPtr(std::size_t r) const noexcept {
    return data.data() + r * numCols;
  }

  void resizeRows(std::size_t newRows) {
    numRows = newRows;
    data.resize(newRows * numCols, 0);
  }

  std::size_t appendZeroRow() {
    const std::size_t idx = numRows;
    ++numRows;
    data.resize(numRows * numCols, 0);
    return idx;
  }
};

FlatMatrix toFlatMatrix(const Matrix &rows, unsigned bitWidth) {
  const std::size_t rCount = rows.size();
  const std::size_t cCount = rCount == 0 ? 0 : rows.front().size();
  FlatMatrix flat(bitWidth, rCount, cCount);
  for (std::size_t r = 0; r < rCount; ++r) {
    std::uint64_t *dst = flat.rowPtr(r);
    const Row &src = rows[r];
    for (std::size_t c = 0; c < cCount; ++c)
      dst[c] = src[c].getZExtValue() & flat.mask;
  }
  return flat;
}

Matrix fromFlatMatrix(const FlatMatrix &flat) {
  Matrix out(flat.numRows, Row(flat.numCols, llvm::APInt(flat.bitWidth, 0)));
  for (std::size_t r = 0; r < flat.numRows; ++r) {
    const std::uint64_t *src = flat.rowPtr(r);
    Row &dst = out[r];
    for (std::size_t c = 0; c < flat.numCols; ++c) {
      if (src[c] != 0)
        dst[c] = llvm::APInt(flat.bitWidth, src[c]);
    }
  }
  return out;
}

int flatLeadingIndex(const std::uint64_t *row, std::size_t cols,
                     std::size_t startCol = 0) noexcept {
  for (std::size_t i = startCol; i < cols; ++i) {
    if (row[i] != 0)
      return static_cast<int>(i);
  }
  return -1;
}

void howellizeFlatUncached(FlatMatrix &mat) {
  if (mat.numRows == 0 || mat.numCols == 0)
    return;
  const std::size_t cols = mat.numCols;
  const std::uint64_t mask = mat.mask;
  const unsigned bitWidth = mat.bitWidth;

  std::vector<int> leadCols(mat.numRows, -1);
  std::vector<llvm::SmallVector<std::size_t, 4>> rowsByLead(cols);
  for (std::size_t r = 0; r < mat.numRows; ++r) {
    const int lead = flatLeadingIndex(mat.rowPtr(r), cols, 0);
    leadCols[r] = lead;
    if (lead >= 0)
      rowsByLead[static_cast<std::size_t>(lead)].push_back(r);
  }

  std::vector<std::size_t> orderedRows;
  orderedRows.reserve(mat.numRows);
  std::vector<std::size_t> nzCols;
  nzCols.reserve(cols);

  for (std::size_t col = 0; col < cols; ++col) {
    const auto &candidates = rowsByLead[col];
    if (candidates.empty())
      continue;

    std::size_t pivotRowIdx = candidates.front();
    unsigned pivotRank = rankOf64(mat.rowPtr(pivotRowIdx)[col], bitWidth);
    for (std::size_t i = 1; i < candidates.size(); ++i) {
      const std::size_t r = candidates[i];
      const unsigned rnk = rankOf64(mat.rowPtr(r)[col], bitWidth);
      if (rnk < pivotRank) {
        pivotRank = rnk;
        pivotRowIdx = r;
      }
    }

    std::uint64_t *pivotRow = mat.rowPtr(pivotRowIdx);
    const std::uint64_t oddPart = pivotRow[col] >> pivotRank;
    const std::uint64_t invOdd = oddInverse64(oddPart, mask);

    nzCols.clear();
    if (invOdd != 1) {
      for (std::size_t c = col; c < cols; ++c) {
        if (pivotRow[c] != 0) {
          pivotRow[c] = (pivotRow[c] * invOdd) & mask;
          if (pivotRow[c] != 0)
            nzCols.push_back(c);
        }
      }
    } else {
      for (std::size_t c = col; c < cols; ++c) {
        if (pivotRow[c] != 0)
          nzCols.push_back(c);
      }
    }

    for (const std::size_t idx : candidates) {
      if (idx == pivotRowIdx)
        continue;
      std::uint64_t *target = mat.rowPtr(idx);
      const unsigned curRank = rankOf64(target[col], bitWidth);
      const std::uint64_t factor =
          ((std::uint64_t{1} << (curRank - pivotRank)) *
           (target[col] >> curRank)) &
          mask;
      if (factor != 0) {
        for (const std::size_t c : nzCols)
          target[c] = (target[c] - factor * pivotRow[c]) & mask;
      }
      const int newLead = flatLeadingIndex(target, cols, col + 1);
      leadCols[idx] = newLead;
      if (newLead >= 0)
        rowsByLead[static_cast<std::size_t>(newLead)].push_back(idx);
    }

    const std::uint64_t *pivConst = mat.rowPtr(pivotRowIdx);
    for (const std::size_t upperIdx : orderedRows) {
      std::uint64_t *upperRow = mat.rowPtr(upperIdx);
      const std::uint64_t factor = upperRow[col] >> pivotRank;
      if (factor == 0)
        continue;
      for (const std::size_t c : nzCols)
        upperRow[c] = (upperRow[c] - factor * pivConst[c]) & mask;
    }

    if (pivConst[col] != 1) {
      const std::uint64_t impliedFactor =
          (std::uint64_t{1} << (bitWidth - pivotRank)) & mask;
      if (impliedFactor != 0) {
        bool nonZero = false;
        for (const std::size_t c : nzCols) {
          if (((pivConst[c] * impliedFactor) & mask) != 0) {
            nonZero = true;
            break;
          }
        }
        if (nonZero) {
          const std::size_t impIdx = mat.appendZeroRow();
          const std::uint64_t *pivRe = mat.rowPtr(pivotRowIdx);
          std::uint64_t *impRow = mat.rowPtr(impIdx);
          for (const std::size_t c : nzCols)
            impRow[c] = (pivRe[c] * impliedFactor) & mask;
          const int impLead = flatLeadingIndex(impRow, cols, col + 1);
          leadCols.push_back(impLead);
          if (impLead >= 0)
            rowsByLead[static_cast<std::size_t>(impLead)].push_back(impIdx);
        }
      }
    }

    orderedRows.push_back(pivotRowIdx);
  }

  if (orderedRows.size() == mat.numRows) {
    bool inOrder = true;
    for (std::size_t i = 0; i < orderedRows.size(); ++i) {
      if (orderedRows[i] != i) {
        inOrder = false;
        break;
      }
    }
    if (inOrder)
      return;
  }

  FlatMatrix reordered(bitWidth, orderedRows.size(), cols);
  for (std::size_t r = 0; r < orderedRows.size(); ++r) {
    std::memcpy(reordered.rowPtr(r), mat.rowPtr(orderedRows[r]),
                cols * sizeof(std::uint64_t));
  }
  mat = std::move(reordered);
}

bool flatIsInHowellForm(const FlatMatrix &mat) {
  if (mat.numRows == 0)
    return true;
  if (mat.numCols == 0)
    return false;
  const std::size_t cols = mat.numCols;
  const unsigned bitWidth = mat.bitWidth;
  int prevLead = -1;
  for (std::size_t r = 0; r < mat.numRows; ++r) {
    const std::uint64_t *row = mat.rowPtr(r);
    const int lead = flatLeadingIndex(row, cols, 0);
    if (lead <= prevLead)
      return false;
    prevLead = lead;
    const unsigned rnk = rankOf64(row[lead], bitWidth);
    if ((row[lead] >> rnk) != 1)
      return false;
    for (std::size_t u = 0; u < r; ++u) {
      if ((mat.rowPtr(u)[lead] >> rnk) != 0)
        return false;
    }
    if (rnk > 0) {
      const std::uint64_t impliedFactor =
          (std::uint64_t{1} << (bitWidth - rnk)) & mat.mask;
      if (impliedFactor != 0) {
        for (std::size_t c = static_cast<std::size_t>(lead) + 1; c < cols; ++c) {
          if (((row[c] * impliedFactor) & mat.mask) != 0)
            return false;
        }
      }
    }
  }
  return true;
}

bool matrixIsInHowellForm(const Matrix &rows, unsigned bitWidth) {
  if (rows.empty())
    return true;
  const std::size_t cols = rows.front().size();
  if (cols == 0)
    return false;
  if (bitWidth <= 64) {
    const std::uint64_t mask = maskForBitWidth(bitWidth);
    int prevLead = -1;
    for (std::size_t r = 0; r < rows.size(); ++r) {
      if (rows[r].size() != cols)
        return false;
      int lead = -1;
      for (std::size_t c = 0; c < cols; ++c) {
        if ((rows[r][c].getZExtValue() & mask) != 0) {
          lead = static_cast<int>(c);
          break;
        }
      }
      if (lead <= prevLead)
        return false;
      prevLead = lead;
      const std::uint64_t piv = rows[r][lead].getZExtValue() & mask;
      const unsigned rnk = rankOf64(piv, bitWidth);
      if ((piv >> rnk) != 1)
        return false;
      for (std::size_t u = 0; u < r; ++u) {
        if (((rows[u][lead].getZExtValue() & mask) >> rnk) != 0)
          return false;
      }
      if (rnk > 0) {
        const std::uint64_t impliedFactor =
            (std::uint64_t{1} << (bitWidth - rnk)) & mask;
        if (impliedFactor != 0) {
          for (std::size_t c = static_cast<std::size_t>(lead) + 1; c < cols;
               ++c) {
            if ((((rows[r][c].getZExtValue() & mask) * impliedFactor) & mask) !=
                0)
              return false;
          }
        }
      }
    }
    return true;
  }
  return false;
}

Row zeroRow(unsigned bitWidth, unsigned cols) {
  return Row(cols, llvm::APInt(bitWidth, 0));
}

bool isZeroRow(const Row &row) {
  return std::all_of(row.begin(), row.end(),
                     [](const llvm::APInt &entry) { return entry.isZero(); });
}

int leadingIndex(const Row &row) {
  for (size_t i = 0; i < row.size(); ++i) {
    if (!row[i].isZero())
      return static_cast<int>(i);
  }
  return -1;
}

unsigned rankOf(const llvm::APInt &value) {
  return value.isZero() ? value.getBitWidth() : value.countTrailingZeros();
}

llvm::APInt oddInverse(const llvm::APInt &odd) {
  unsigned bitWidth = odd.getBitWidth();
  if (bitWidth <= 64) {
    return llvm::APInt(bitWidth, oddInverse64(odd.getZExtValue(),
                                              maskForBitWidth(bitWidth)));
  }
  llvm::APInt inv(bitWidth, 1);
  llvm::APInt two(bitWidth, 2);
  for (unsigned bits = 1; bits < bitWidth; bits <<= 1)
    inv *= (two - odd * inv);
  return inv;
}

void scaleRow(Row &row, const llvm::APInt &factor) {
  for (auto &entry : row)
    entry *= factor;
}

void subtractScaledRow(Row &row, const Row &pivot, const llvm::APInt &factor) {
  if (factor.isZero())
    return;
  for (size_t i = 0; i < row.size(); ++i)
    row[i] -= factor * pivot[i];
}

Matrix howellizeUncachedAPInt(Matrix rows, unsigned bitWidth) {
  if (rows.empty())
    return rows;
  const size_t cols = rows.front().size();
  size_t nextRow = 0;

  for (size_t col = 0; col < cols; ++col) {
    std::vector<size_t> candidates;
    for (size_t r = nextRow; r < rows.size(); ++r) {
      if (leadingIndex(rows[r]) == static_cast<int>(col))
        candidates.push_back(r);
    }
    if (candidates.empty())
      continue;

    size_t pivotPos = candidates.front();
    for (size_t idx : candidates) {
      if (rankOf(rows[idx][col]) < rankOf(rows[pivotPos][col]))
        pivotPos = idx;
    }

    unsigned pivotRank = rankOf(rows[pivotPos][col]);
    llvm::APInt oddPart = rows[pivotPos][col].lshr(pivotRank);
    scaleRow(rows[pivotPos], oddInverse(oddPart));

    for (size_t idx : candidates) {
      if (idx == pivotPos)
        continue;
      unsigned curRank = rankOf(rows[idx][col]);
      llvm::APInt factor(bitWidth, 1);
      factor <<= (curRank - pivotRank);
      factor *= rows[idx][col].lshr(curRank);
      subtractScaledRow(rows[idx], rows[pivotPos], factor);
    }

    rows.erase(std::remove_if(rows.begin(), rows.end(), isZeroRow), rows.end());
    auto it =
        std::find_if(rows.begin() + nextRow, rows.end(), [col](const Row &row) {
          return leadingIndex(row) == static_cast<int>(col);
        });
    if (it == rows.end())
      continue;
    std::iter_swap(rows.begin() + nextRow, it);

    const Row pivot = rows[nextRow];
    for (size_t upper = 0; upper < nextRow; ++upper) {
      llvm::APInt factor = rows[upper][col].lshr(pivotRank);
      if (!factor.isZero())
        subtractScaledRow(rows[upper], pivot, factor);
    }

    if (!rows[nextRow][col].isOne()) {
      llvm::APInt factor(bitWidth, 1);
      factor <<= (bitWidth - pivotRank);
      Row implied = rows[nextRow];
      scaleRow(implied, factor);
      if (!isZeroRow(implied))
        rows.push_back(std::move(implied));
    }

    ++nextRow;
  }

  rows.erase(std::remove_if(rows.begin(), rows.end(), isZeroRow), rows.end());
  return rows;
}

Matrix howellizeUncached(Matrix rows, unsigned bitWidth) {
  if (rows.empty())
    return rows;
  if (bitWidth <= 64) {
    FlatMatrix flat = toFlatMatrix(rows, bitWidth);
    if (flatIsInHowellForm(flat))
      return rows;
    howellizeFlatUncached(flat);
    return fromFlatMatrix(flat);
  }
  return howellizeUncachedAPInt(std::move(rows), bitWidth);
}

Matrix howellize(Matrix rows, unsigned bitWidth) {
  ++cacheStats.normalizations;
  if (!cacheCapacity)
    return howellizeUncached(std::move(rows), bitWidth);
  auto key = makeSparseKey(rows, bitWidth);
  auto found = normalizationCache.find(key);
  if (found != normalizationCache.end()) {
    ++cacheStats.normalizationHits;
    return found->second;
  }
  auto result = howellizeUncached(std::move(rows), bitWidth);
  if (normalizationCache.size() >= cacheCapacity)
    normalizationCache.clear();
  normalizationCache.emplace(std::move(key), result);
  if (normalizationCache.size() < cacheCapacity) {
    auto resKey = makeSparseKey(result, bitWidth);
    normalizationCache.try_emplace(std::move(resKey), result);
  }
  return result;
}

std::shared_ptr<const detail::AffineSparseMeta>
buildMetaFromSparseRows(unsigned bitWidth, std::size_t numCols,
                        std::vector<SparseRow> sparseRows, bool knownHowell,
                        bool knownNotBottom, const Matrix &constraints) {
  auto meta = std::make_shared<detail::AffineSparseMeta>();
  meta->bitWidth = bitWidth;
  meta->numRows = sparseRows.size();
  meta->numCols = numCols;
  const unsigned vars = numVarsFor(bitWidth);
  meta->vars = (numCols == 2 * static_cast<std::size_t>(vars) + 1) ? vars : 0u;
  meta->rows = std::move(sparseRows);

  const std::uint64_t mask = maskForBitWidth(bitWidth);
  const std::uint64_t negOne = (~std::uint64_t{0}) & mask;

  meta->key.width = bitWidth;
  meta->key.rows = static_cast<std::uint32_t>(meta->numRows);
  meta->key.cols = static_cast<std::uint32_t>(numCols);
  std::uint64_t h = mixHash64(bitWidth, meta->key.rows);
  h = mixHash64(h, meta->key.cols);

  bool bottom = false;
  std::vector<unsigned> colHits(2 * static_cast<std::size_t>(meta->vars), 0);
  std::vector<bool> hasIdRow(meta->vars, false);

  for (std::size_t r = 0; r < meta->numRows; ++r) {
    const auto &sr = meta->rows[r];
    if (!knownNotBottom && sr.entries.size() == 1 &&
        sr.entries.front().first == numCols - 1 &&
        sr.entries.front().second != 0) {
      bottom = true;
    }
    for (const auto &kv : sr.entries) {
      const std::uint64_t pos = (static_cast<std::uint64_t>(r) << 32) | kv.first;
      meta->key.words.push_back(pos);
      meta->key.words.push_back(kv.second);
      h = mixHash64(h, pos);
      h = mixHash64(h, kv.second);
      if (meta->vars > 0 && kv.first < 2 * meta->vars)
        ++colHits[kv.first];
    }
    if (meta->vars > 0 && sr.entries.size() == 2) {
      const auto &e0 = sr.entries[0];
      const auto &e1 = sr.entries[1];
      if (e0.first < meta->vars && e1.first == meta->vars + e0.first &&
          e0.second == 1 && e1.second == negOne) {
        hasIdRow[e0.first] = true;
      }
    }
  }
  meta->key.hash = static_cast<std::size_t>(h);
  meta->isBottom = !knownNotBottom ? bottom : false;

  if (meta->vars > 0) {
    meta->varRoles.assign(meta->vars, VarRole::Active);
    for (unsigned v = 0; v < meta->vars; ++v) {
      if (colHits[v] == 0 && colHits[meta->vars + v] == 0)
        meta->varRoles[v] = VarRole::InertZero;
      else if (colHits[v] == 1 && colHits[meta->vars + v] == 1 &&
               hasIdRow[v])
        meta->varRoles[v] = VarRole::InertId;
    }
  }

  if (knownHowell) {
    meta->isHowell = true;
  } else if (meta->numRows == 0) {
    meta->isHowell = true;
  } else if (numCols == 0) {
    meta->isHowell = false;
  } else {
    bool howell = true;
    int prevLead = -1;
    // Check Howell conditions in O(nnz + row*upper) cleanly over sparse rows.
    for (std::size_t r = 0; r < meta->numRows && howell; ++r) {
      const auto &sr = meta->rows[r];
      if (sr.lead <= prevLead) {
        howell = false;
        break;
      }
      prevLead = sr.lead;
      const std::uint64_t piv = sr.entries.front().second;
      const unsigned rnk = rankOf64(piv, bitWidth);
      if ((piv >> rnk) != 1) {
        howell = false;
        break;
      }
      for (std::size_t u = 0; u < r; ++u) {
        for (const auto &kv : meta->rows[u].entries) {
          if (kv.first == static_cast<std::uint32_t>(sr.lead)) {
            if ((kv.second >> rnk) != 0)
              howell = false;
            break;
          }
          if (kv.first > static_cast<std::uint32_t>(sr.lead))
            break;
        }
        if (!howell)
          break;
      }
      if (howell && rnk > 0) {
        const std::uint64_t impliedFactor =
            (std::uint64_t{1} << (bitWidth - rnk)) & mask;
        if (impliedFactor != 0) {
          for (std::size_t idx = 1; idx < sr.entries.size(); ++idx) {
            if (((sr.entries[idx].second * impliedFactor) & mask) != 0) {
              howell = false;
              break;
            }
          }
        }
      }
    }
    meta->isHowell = howell;
  }

  if (meta->numRows > 0 && numCols > 0) {
    for (std::size_t r = 0; r < meta->numRows; ++r) {
      meta->samples.emplace_back(r, 0,
                                 constraints[r][0].getZExtValue() & mask);
      if (numCols > 1) {
        meta->samples.emplace_back(
            r, numCols - 1, constraints[r][numCols - 1].getZExtValue() & mask);
      }
      if (meta->rows[r].lead > 0 &&
          static_cast<std::size_t>(meta->rows[r].lead) < numCols - 1) {
        const std::size_t lc = static_cast<std::size_t>(meta->rows[r].lead);
        meta->samples.emplace_back(r, lc,
                                   constraints[r][lc].getZExtValue() & mask);
      }
    }
  }
  return meta;
}

std::shared_ptr<const detail::AffineSparseMeta>
getValidMeta(const AffineRelationComponent &comp) {
  if (comp.bitWidth > 64)
    return nullptr;
  const std::size_t nRows = comp.constraints.size();
  const std::size_t nCols = nRows == 0 ? 0 : comp.constraints.front().size();
  const std::uint64_t mask = maskForBitWidth(comp.bitWidth);
  const auto &m = comp.meta;
  if (m && m->bitWidth == comp.bitWidth && m->numRows == nRows &&
      m->numCols == nCols) {
    bool valid = true;
    for (const auto &row : comp.constraints) {
      if (row.size() != nCols) {
        valid = false;
        break;
      }
    }
    if (valid) {
      for (const auto &s : m->samples) {
        const std::size_t r = std::get<0>(s);
        const std::size_t c = std::get<1>(s);
        if ((comp.constraints[r][c].getZExtValue() & mask) != std::get<2>(s)) {
          valid = false;
          break;
        }
      }
    }
    if (valid && nRows <= 8) {
      // Exact verification for small unit-test matrices.
      for (std::size_t r = 0; r < nRows && valid; ++r) {
        const auto &src = comp.constraints[r];
        const auto &exp = m->rows[r].entries;
        std::size_t eIdx = 0;
        for (std::size_t c = 0; c < nCols; ++c) {
          const std::uint64_t v = src[c].getZExtValue() & mask;
          if (v != 0) {
            if (eIdx >= exp.size() || exp[eIdx].first != c ||
                exp[eIdx].second != v) {
              valid = false;
              break;
            }
            ++eIdx;
          }
        }
        if (eIdx != exp.size())
          valid = false;
      }
    }
    if (valid)
      return m;
  }

  for (const auto &row : comp.constraints) {
    if (row.size() != nCols)
      return nullptr;
  }
  std::vector<SparseRow> sparseRows;
  sparseRows.reserve(nRows);
  for (std::size_t r = 0; r < nRows; ++r) {
    SparseRow sr;
    const Row &src = comp.constraints[r];
    for (std::size_t c = 0; c < nCols; ++c) {
      const std::uint64_t v = src[c].getZExtValue() & mask;
      if (v != 0) {
        if (sr.lead < 0)
          sr.lead = static_cast<int>(c);
        sr.entries.emplace_back(static_cast<std::uint32_t>(c), v);
      }
    }
    sparseRows.push_back(std::move(sr));
  }
  auto built = buildMetaFromSparseRows(comp.bitWidth, nCols,
                                       std::move(sparseRows), false, false,
                                       comp.constraints);
  comp.meta = built;
  return built;
}

AffineRelationComponent makeIdentityComponent(unsigned bitWidth) {
  const unsigned vars = numVarsFor(bitWidth);
  if (cachedIdentityWidth == bitWidth &&
      cachedIdentityComponent.constraints.size() == vars) {
    return cachedIdentityComponent;
  }
  AffineRelationComponent component;
  component.bitWidth = bitWidth;
  component.constraints.reserve(vars);
  std::vector<SparseRow> sparseRows;
  if (bitWidth <= 64)
    sparseRows.reserve(vars);
  const std::uint64_t mask = maskForBitWidth(bitWidth);
  const std::uint64_t negOne = (~std::uint64_t{0}) & mask;
  const llvm::APInt one(bitWidth, 1);
  const llvm::APInt negOneAP(bitWidth, -1, true);
  for (unsigned i = 0; i < vars; ++i) {
    Row row = zeroRow(bitWidth, 2 * vars + 1);
    row[i] = one;
    row[vars + i] = negOneAP;
    component.constraints.push_back(std::move(row));
    if (bitWidth <= 64) {
      SparseRow sr;
      sr.lead = static_cast<int>(i);
      sr.entries.emplace_back(i, 1);
      sr.entries.emplace_back(vars + i, negOne);
      sparseRows.push_back(std::move(sr));
    }
  }
  if (bitWidth <= 64) {
    component.meta = buildMetaFromSparseRows(bitWidth, 2 * vars + 1,
                                             std::move(sparseRows), true, true,
                                             component.constraints);
  }
  cachedIdentityWidth = bitWidth;
  cachedIdentityComponent = component;
  return component;
}

AffineRelationComponent bottomComponent(unsigned bitWidth) {
  AffineRelationComponent component;
  component.bitWidth = bitWidth;
  const unsigned vars = numVarsFor(bitWidth);
  const std::size_t cols = 2 * static_cast<std::size_t>(vars) + 1;
  Row row = zeroRow(bitWidth, static_cast<unsigned>(cols));
  row.back() = llvm::APInt(bitWidth, 1);
  component.constraints.push_back(std::move(row));
  if (bitWidth <= 64) {
    SparseRow sr;
    sr.lead = static_cast<int>(cols - 1);
    sr.entries.emplace_back(static_cast<std::uint32_t>(cols - 1), 1);
    component.meta = buildMetaFromSparseRows(bitWidth, cols, {std::move(sr)},
                                             true, false,
                                             component.constraints);
  }
  return component;
}

bool componentIsBottom(const AffineRelationComponent &component) {
  if (auto m = getValidMeta(component))
    return m->isBottom;
  for (const Row &row : component.constraints) {
    if (!row.empty() && !row.back().isZero() &&
        std::all_of(row.begin(), row.end() - 1,
                    [](const llvm::APInt &entry) { return entry.isZero(); }))
      return true;
  }
  return false;
}

FlatMatrix restrictFlatToActive(const AffineRelationComponent &comp,
                                unsigned vars,
                                const std::vector<unsigned> &activeVars,
                                unsigned bitWidth);

AffineRelationComponent
expandFlatWithInert(const FlatMatrix &activeProj, unsigned vars,
                    const std::vector<unsigned> &activeVars,
                    const std::vector<VarRole> &roles, unsigned bitWidth);

AffineRelationComponent normalizeComponent(AffineRelationComponent component) {
  if (component.bitWidth <= 64 && !component.constraints.empty()) {
    const unsigned bitWidth = component.bitWidth;
    const unsigned vars = numVarsFor(bitWidth);
    if (auto m = getValidMeta(component)) {
      if (m->isBottom)
        return bottomComponent(bitWidth);
      if (m->isHowell)
        return component;
      if (vars > 8 && m->vars == vars) {
        std::vector<unsigned> activeVars;
        activeVars.reserve(vars);
        for (unsigned v = 0; v < vars; ++v) {
          if (m->varRoles[v] == VarRole::Active)
            activeVars.push_back(v);
        }
        if (activeVars.size() < vars) {
          FlatMatrix act =
              restrictFlatToActive(component, vars, activeVars, bitWidth);
          ++cacheStats.normalizations;
          howellizeFlatUncached(act);
          const std::size_t nCols = act.numCols;
          for (std::size_t r = 0; r < act.numRows; ++r) {
            const std::uint64_t *row = act.rowPtr(r);
            if (row[nCols - 1] != 0 &&
                flatLeadingIndex(row, nCols, 0) == static_cast<int>(nCols - 1))
              return bottomComponent(bitWidth);
          }
          return expandFlatWithInert(act, vars, activeVars, m->varRoles,
                                     bitWidth);
        }
      }
    }
  }
  component.constraints =
      howellize(std::move(component.constraints), component.bitWidth);
  component.meta.reset();
  if (component.bitWidth <= 64)
    getValidMeta(component);
  for (const Row &row : component.constraints) {
    // A genuine contradiction is a row [0 … 0 | c] whose only nonzero entry is
    // the augmented (constant) term — the LAST column. Using a fixed 2*vars
    // index here mis-fires when normalizeComponent runs on the wider
    // intermediate matrices built by composeComponent (3*vars+1) /
    // joinComponent (4*vars+2), where column 2*vars is a middle variable, not
    // the constant — turning a satisfiable inhomogeneous relation (e.g. v' = u
    // + 1) into a false bottom. Anchor on the row's own last column instead.
    if (!row.empty() && leadingIndex(row) == static_cast<int>(row.size()) - 1 &&
        !row.back().isZero()) {
      return bottomComponent(component.bitWidth);
    }
  }
  return component;
}

AffineRelationComponent projectSuffix(const AffineRelationComponent &component,
                                      unsigned keepCols) {
  if (component.constraints.empty())
    return component;
  const size_t totalCols = component.constraints.front().size();
  const size_t dropCols = totalCols - keepCols;
  Matrix rows = howellize(component.constraints, component.bitWidth);
  Matrix projected;
  for (const Row &row : rows) {
    int lead = leadingIndex(row);
    if (lead < 0 || static_cast<size_t>(lead) < dropCols)
      continue;
    Row keep(row.begin() + dropCols, row.end());
    if (!isZeroRow(keep))
      projected.push_back(std::move(keep));
  }
  AffineRelationComponent out;
  out.bitWidth = component.bitWidth;
  out.constraints = std::move(projected);
  if (!matrixIsInHowellForm(out.constraints, component.bitWidth))
    out.constraints = howellize(std::move(out.constraints), component.bitWidth);
  return out;
}

std::vector<VarRole>
classifyTwoOperandVarRoles(const AffineRelationComponent &a,
                           const AffineRelationComponent &b, unsigned vars,
                           unsigned bitWidth) {
  std::vector<VarRole> roles(vars, VarRole::Active);
  if (vars == 0 || bitWidth > 64)
    return roles;

  const auto ma = getValidMeta(a);
  const auto mb = getValidMeta(b);
  if (ma && mb && ma->varRoles.size() == vars && mb->varRoles.size() == vars) {
    for (unsigned v = 0; v < vars; ++v) {
      if (ma->varRoles[v] == VarRole::InertZero &&
          mb->varRoles[v] == VarRole::InertZero) {
        roles[v] = VarRole::InertZero;
      } else if (ma->varRoles[v] == VarRole::InertId &&
                 mb->varRoles[v] == VarRole::InertId) {
        roles[v] = VarRole::InertId;
      }
    }
    return roles;
  }

  return roles;
}

FlatMatrix restrictFlatToActive(const AffineRelationComponent &comp,
                                unsigned vars,
                                const std::vector<unsigned> &activeVars,
                                unsigned bitWidth) {
  const std::size_t activeCount = activeVars.size();
  if (auto meta = getValidMeta(comp)) {
    std::vector<int> fullToAct(vars, -1);
    for (std::size_t i = 0; i < activeCount; ++i)
      fullToAct[activeVars[i]] = static_cast<int>(i);

    FlatMatrix out(bitWidth, 0, 2 * activeCount + 1);
    out.data.reserve(meta->rows.size() * (2 * activeCount + 1));
    for (const auto &sr : meta->rows) {
      bool touchesActive = false;
      for (const auto &kv : sr.entries) {
        const unsigned col = kv.first;
        if (col == 2 * vars) {
          touchesActive = true;
          break;
        }
        const unsigned v = col < vars ? col : (col - vars);
        if (v < vars && fullToAct[v] >= 0) {
          touchesActive = true;
          break;
        }
      }
      if (!touchesActive)
        continue;
      const std::size_t rIdx = out.appendZeroRow();
      std::uint64_t *dst = out.rowPtr(rIdx);
      for (const auto &kv : sr.entries) {
        const unsigned col = kv.first;
        if (col == 2 * vars) {
          dst[2 * activeCount] = kv.second;
        } else if (col < vars) {
          const int actIdx = fullToAct[col];
          if (actIdx >= 0)
            dst[static_cast<std::size_t>(actIdx)] = kv.second;
        } else {
          const unsigned v = col - vars;
          if (v < vars) {
            const int actIdx = fullToAct[v];
            if (actIdx >= 0)
              dst[activeCount + static_cast<std::size_t>(actIdx)] = kv.second;
          }
        }
      }
    }
    return out;
  }

  const auto &m = comp.constraints;
  const std::uint64_t mask = maskForBitWidth(bitWidth);
  FlatMatrix out(bitWidth, 0, 2 * activeCount + 1);
  out.data.reserve(m.size() * (2 * activeCount + 1));
  for (const Row &row : m) {
    bool touchesActive = (row.back().getZExtValue() & mask) != 0;
    if (!touchesActive) {
      for (unsigned i = 0; i < activeCount; ++i) {
        const unsigned v = activeVars[i];
        if ((row[v].getZExtValue() & mask) != 0 ||
            (row[vars + v].getZExtValue() & mask) != 0) {
          touchesActive = true;
          break;
        }
      }
    }
    if (!touchesActive)
      continue;
    const std::size_t rIdx = out.appendZeroRow();
    std::uint64_t *dst = out.rowPtr(rIdx);
    for (unsigned i = 0; i < activeCount; ++i) {
      const unsigned v = activeVars[i];
      dst[i] = row[v].getZExtValue() & mask;
      dst[activeCount + i] = row[vars + v].getZExtValue() & mask;
    }
    dst[2 * activeCount] = row.back().getZExtValue() & mask;
  }
  return out;
}

AffineRelationComponent
expandFlatWithInert(const FlatMatrix &activeProj, unsigned vars,
                    const std::vector<unsigned> &activeVars,
                    const std::vector<VarRole> &roles, unsigned bitWidth) {
  AffineRelationComponent out;
  out.bitWidth = bitWidth;
  const std::size_t m = activeVars.size();
  const std::size_t fullCols = 2 * static_cast<std::size_t>(vars) + 1;
  const llvm::APInt one(bitWidth, 1);
  const llvm::APInt negOne(bitWidth, -1, true);
  const std::uint64_t negOne64 = (~std::uint64_t{0}) & maskForBitWidth(bitWidth);

  std::vector<std::pair<std::size_t, std::size_t>> preRows;
  std::vector<std::size_t> postRows;
  preRows.reserve(activeProj.numRows);
  postRows.reserve(activeProj.numRows);
  for (std::size_t r = 0; r < activeProj.numRows; ++r) {
    const std::uint64_t *src = activeProj.rowPtr(r);
    const int lead = flatLeadingIndex(src, activeProj.numCols, 0);
    if (lead < 0)
      continue;
    if (static_cast<std::size_t>(lead) < m)
      preRows.emplace_back(r, activeVars[static_cast<std::size_t>(lead)]);
    else
      postRows.push_back(r);
  }

  std::vector<SparseRow> sparseRows;
  sparseRows.reserve(vars + activeProj.numRows);

  auto pushExpandedRow = [&](std::size_t r) {
    Row expanded = zeroRow(bitWidth, static_cast<unsigned>(fullCols));
    SparseRow sr;
    const std::uint64_t *src = activeProj.rowPtr(r);
    for (std::size_t i = 0; i < m; ++i) {
      if (src[i] != 0) {
        const std::uint32_t col = activeVars[i];
        expanded[col] = llvm::APInt(bitWidth, src[i]);
        if (sr.lead < 0)
          sr.lead = static_cast<int>(col);
        sr.entries.emplace_back(col, src[i]);
      }
    }
    for (std::size_t i = 0; i < m; ++i) {
      if (src[m + i] != 0) {
        const std::uint32_t col = vars + activeVars[i];
        expanded[col] = llvm::APInt(bitWidth, src[m + i]);
        if (sr.lead < 0)
          sr.lead = static_cast<int>(col);
        sr.entries.emplace_back(col, src[m + i]);
      }
    }
    if (src[2 * m] != 0) {
      const std::uint32_t col = static_cast<std::uint32_t>(2 * vars);
      expanded.back() = llvm::APInt(bitWidth, src[2 * m]);
      if (sr.lead < 0)
        sr.lead = static_cast<int>(col);
      sr.entries.emplace_back(col, src[2 * m]);
    }
    out.constraints.push_back(std::move(expanded));
    sparseRows.push_back(std::move(sr));
  };

  const AffineRelationComponent *idTemplate = nullptr;
  if (cachedIdentityWidth == bitWidth &&
      cachedIdentityComponent.constraints.size() == vars) {
    idTemplate = &cachedIdentityComponent;
  }

  std::size_t preCursor = 0;
  for (unsigned v = 0; v < vars; ++v) {
    while (preCursor < preRows.size() && preRows[preCursor].second < v) {
      pushExpandedRow(preRows[preCursor].first);
      ++preCursor;
    }
    if (roles[v] == VarRole::InertId) {
      if (idTemplate != nullptr) {
        out.constraints.push_back(idTemplate->constraints[v]);
      } else {
        Row idRow = zeroRow(bitWidth, static_cast<unsigned>(fullCols));
        idRow[v] = one;
        idRow[vars + v] = negOne;
        out.constraints.push_back(std::move(idRow));
      }
      SparseRow sr;
      sr.lead = static_cast<int>(v);
      sr.entries.emplace_back(v, 1);
      sr.entries.emplace_back(vars + v, negOne64);
      sparseRows.push_back(std::move(sr));
    }
    while (preCursor < preRows.size() && preRows[preCursor].second == v) {
      pushExpandedRow(preRows[preCursor].first);
      ++preCursor;
    }
  }
  while (preCursor < preRows.size()) {
    pushExpandedRow(preRows[preCursor].first);
    ++preCursor;
  }
  for (const std::size_t r : postRows)
    pushExpandedRow(r);

  out.meta = buildMetaFromSparseRows(bitWidth, fullCols, std::move(sparseRows),
                                     true, true, out.constraints);
  return out;
}

FlatMatrix sliceFlatSuffix(const FlatMatrix &flat, std::size_t keepCols) {
  if (flat.numRows == 0 || flat.numCols == keepCols)
    return flat;
  const std::size_t dropCols = flat.numCols - keepCols;
  FlatMatrix out(flat.bitWidth, 0, keepCols);
  out.data.reserve(flat.numRows * keepCols);
  for (std::size_t r = 0; r < flat.numRows; ++r) {
    const std::uint64_t *src = flat.rowPtr(r);
    const int lead = flatLeadingIndex(src, flat.numCols, 0);
    if (lead < 0 || static_cast<std::size_t>(lead) < dropCols)
      continue;
    const std::size_t dstR = out.appendZeroRow();
    std::memcpy(out.rowPtr(dstR), src + dropCols,
                keepCols * sizeof(std::uint64_t));
  }
  return out;
}

AffineRelationComponent composeComponent(const AffineRelationComponent &outer,
                                         const AffineRelationComponent &inner) {
  if (componentIsBottom(outer) || componentIsBottom(inner))
    return bottomComponent(outer.bitWidth);
  const unsigned bitWidth = outer.bitWidth;
  const unsigned vars = numVarsFor(bitWidth);
  if (bitWidth <= 64 && vars > 0) {
    const auto roles =
        classifyTwoOperandVarRoles(outer, inner, vars, bitWidth);
    std::vector<unsigned> activeVars;
    activeVars.reserve(vars);
    for (unsigned v = 0; v < vars; ++v) {
      if (roles[v] == VarRole::Active)
        activeVars.push_back(v);
    }
    const std::size_t m = activeVars.size();
    const FlatMatrix outerAct =
        restrictFlatToActive(outer, vars, activeVars, bitWidth);
    const FlatMatrix innerAct =
        restrictFlatToActive(inner, vars, activeVars, bitWidth);
    FlatMatrix lifted(bitWidth, innerAct.numRows + outerAct.numRows, 3 * m + 1);
    for (std::size_t r = 0; r < innerAct.numRows; ++r) {
      const std::uint64_t *src = innerAct.rowPtr(r);
      std::uint64_t *dst = lifted.rowPtr(r);
      std::memcpy(dst, src + m, m * sizeof(std::uint64_t));
      std::memcpy(dst + m, src, m * sizeof(std::uint64_t));
      dst[3 * m] = src[2 * m];
    }
    for (std::size_t r = 0; r < outerAct.numRows; ++r) {
      const std::uint64_t *src = outerAct.rowPtr(r);
      std::uint64_t *dst = lifted.rowPtr(innerAct.numRows + r);
      std::memcpy(dst, src, m * sizeof(std::uint64_t));
      std::memcpy(dst + 2 * m, src + m, m * sizeof(std::uint64_t));
      dst[3 * m] = src[2 * m];
    }

    if (cacheCapacity && m <= 8 && lifted.numRows <= 16) {
      Matrix liftedAP = fromFlatMatrix(lifted);
      AffineRelationComponent tmp;
      tmp.bitWidth = bitWidth;
      tmp.constraints = std::move(liftedAP);
      tmp = normalizeComponent(std::move(tmp));
      if (componentIsBottom(tmp))
        return bottomComponent(bitWidth);
      AffineRelationComponent projected = projectSuffix(
          tmp, static_cast<unsigned>(2 * m + 1));
      if (m == vars)
        return projected;
      FlatMatrix projFlat = toFlatMatrix(projected.constraints, bitWidth);
      return expandFlatWithInert(projFlat, vars, activeVars, roles, bitWidth);
    }

    ++cacheStats.normalizations;
    howellizeFlatUncached(lifted);
    for (std::size_t r = 0; r < lifted.numRows; ++r) {
      const std::uint64_t *row = lifted.rowPtr(r);
      if (row[3 * m] != 0 &&
          flatLeadingIndex(row, 3 * m + 1, 0) == static_cast<int>(3 * m))
        return bottomComponent(bitWidth);
    }
    FlatMatrix projFlat = sliceFlatSuffix(lifted, 2 * m + 1);
    return expandFlatWithInert(projFlat, vars, activeVars, roles, bitWidth);
  }

  Matrix rows;
  for (const Row &row : inner.constraints) {
    Row lifted = zeroRow(outer.bitWidth, 3 * vars + 1);
    std::copy(row.begin() + vars, row.begin() + 2 * vars, lifted.begin());
    std::copy(row.begin(), row.begin() + vars, lifted.begin() + vars);
    lifted.back() = row.back();
    rows.push_back(std::move(lifted));
  }
  for (const Row &row : outer.constraints) {
    Row lifted = zeroRow(outer.bitWidth, 3 * vars + 1);
    std::copy(row.begin(), row.begin() + vars, lifted.begin());
    std::copy(row.begin() + vars, row.begin() + 2 * vars,
              lifted.begin() + 2 * vars);
    lifted.back() = row.back();
    rows.push_back(std::move(lifted));
  }
  AffineRelationComponent tmp;
  tmp.bitWidth = outer.bitWidth;
  tmp.constraints = std::move(rows);
  tmp = normalizeComponent(std::move(tmp));
  return projectSuffix(tmp, 2 * vars + 1);
}

AffineRelationComponent joinComponent(const AffineRelationComponent &lhs,
                                      const AffineRelationComponent &rhs) {
  if (componentIsBottom(lhs))
    return rhs;
  if (componentIsBottom(rhs))
    return lhs;
  const unsigned bitWidth = lhs.bitWidth;
  const unsigned vars = numVarsFor(bitWidth);
  if (bitWidth <= 64 && vars > 0) {
    const auto roles =
        classifyTwoOperandVarRoles(lhs, rhs, vars, bitWidth);
    std::vector<unsigned> activeVars;
    activeVars.reserve(vars);
    for (unsigned v = 0; v < vars; ++v) {
      if (roles[v] == VarRole::Active)
        activeVars.push_back(v);
    }
    const std::size_t m = activeVars.size();
    const std::size_t halfCols = 2 * m + 1;
    const FlatMatrix lhsAct =
        restrictFlatToActive(lhs, vars, activeVars, bitWidth);
    const FlatMatrix rhsAct =
        restrictFlatToActive(rhs, vars, activeVars, bitWidth);
    FlatMatrix lifted(bitWidth, lhsAct.numRows + rhsAct.numRows, 2 * halfCols);
    const std::uint64_t mask = lifted.mask;
    for (std::size_t r = 0; r < lhsAct.numRows; ++r) {
      const std::uint64_t *src = lhsAct.rowPtr(r);
      std::uint64_t *dst = lifted.rowPtr(r);
      for (std::size_t c = 0; c < halfCols; ++c)
        dst[c] = (0 - src[c]) & mask;
      std::memcpy(dst + halfCols, src, halfCols * sizeof(std::uint64_t));
    }
    for (std::size_t r = 0; r < rhsAct.numRows; ++r) {
      const std::uint64_t *src = rhsAct.rowPtr(r);
      std::uint64_t *dst = lifted.rowPtr(lhsAct.numRows + r);
      std::memcpy(dst, src, halfCols * sizeof(std::uint64_t));
    }

    ++cacheStats.normalizations;
    howellizeFlatUncached(lifted);
    for (std::size_t r = 0; r < lifted.numRows; ++r) {
      const std::uint64_t *row = lifted.rowPtr(r);
      if (row[2 * halfCols - 1] != 0 &&
          flatLeadingIndex(row, 2 * halfCols, 0) ==
              static_cast<int>(2 * halfCols - 1))
        return bottomComponent(bitWidth);
    }
    FlatMatrix projFlat = sliceFlatSuffix(lifted, halfCols);
    return expandFlatWithInert(projFlat, vars, activeVars, roles, bitWidth);
  }

  Matrix rows;
  for (const Row &row : lhs.constraints) {
    Row lifted = zeroRow(lhs.bitWidth, 4 * vars + 2);
    for (unsigned i = 0; i < 2 * vars + 1; ++i)
      lifted[i] = -row[i];
    std::copy(row.begin(), row.end(), lifted.begin() + 2 * vars + 1);
    rows.push_back(std::move(lifted));
  }
  for (const Row &row : rhs.constraints) {
    Row lifted = zeroRow(lhs.bitWidth, 4 * vars + 2);
    std::copy(row.begin(), row.end(), lifted.begin());
    rows.push_back(std::move(lifted));
  }
  AffineRelationComponent tmp;
  tmp.bitWidth = lhs.bitWidth;
  tmp.constraints = std::move(rows);
  tmp = normalizeComponent(std::move(tmp));
  return projectSuffix(tmp, 2 * vars + 1);
}

AffineRelationComponent meetComponent(const AffineRelationComponent &lhs,
                                      const AffineRelationComponent &rhs) {
  if (componentIsBottom(lhs) || componentIsBottom(rhs))
    return bottomComponent(lhs.bitWidth);
  AffineRelationComponent out;
  out.bitWidth = lhs.bitWidth;
  out.constraints = lhs.constraints;
  out.constraints.insert(out.constraints.end(), rhs.constraints.begin(),
                         rhs.constraints.end());
  return normalizeComponent(std::move(out));
}

AffineRelationComponent
projectAwayColumns(const AffineRelationComponent &component,
                   const std::vector<unsigned> &dropCols, unsigned totalCols) {
  if (componentIsBottom(component) || dropCols.empty() ||
      component.constraints.empty())
    return component;

  if (component.bitWidth <= 64) {
    const std::uint64_t mask = maskForBitWidth(component.bitWidth);
    std::vector<bool> drop(totalCols, false);
    for (unsigned col : dropCols) {
      if (col < totalCols)
        drop[col] = true;
    }

    // Drop any zero columns and rows whose only dropped nonzeros are unique
    // singletons (cannot eliminate against any other row -> dropped safely).
    FlatMatrix flat = toFlatMatrix(component.constraints, component.bitWidth);
    std::vector<unsigned> colHits(totalCols, 0);
    for (std::size_t r = 0; r < flat.numRows; ++r) {
      const std::uint64_t *row = flat.rowPtr(r);
      for (std::size_t c = 0; c < totalCols; ++c) {
        if ((row[c] & mask) != 0)
          ++colHits[c];
      }
    }

    std::vector<bool> rowEliminated(flat.numRows, false);
    for (std::size_t r = 0; r < flat.numRows; ++r) {
      const std::uint64_t *row = flat.rowPtr(r);
      bool hasDroppedNz = false;
      bool allDroppedUnique = true;
      for (std::size_t c = 0; c < totalCols; ++c) {
        if (drop[c] && (row[c] & mask) != 0) {
          hasDroppedNz = true;
          if (colHits[c] != 1) {
            allDroppedUnique = false;
            break;
          }
        }
      }
      if (hasDroppedNz && allDroppedUnique) {
        rowEliminated[r] = true;
        for (std::size_t c = 0; c < totalCols; ++c) {
          if (drop[c] && (row[c] & mask) != 0)
            drop[c] = false;
        }
      }
    }

    std::vector<unsigned> activeDrops;
    for (unsigned c = 0; c < totalCols; ++c) {
      if (drop[c] && colHits[c] > 0)
        activeDrops.push_back(c);
    }

    if (activeDrops.empty()) {
      Matrix kept;
      kept.reserve(flat.numRows);
      for (std::size_t r = 0; r < flat.numRows; ++r) {
        if (!rowEliminated[r])
          kept.push_back(component.constraints[r]);
      }
      AffineRelationComponent out;
      out.bitWidth = component.bitWidth;
      out.constraints = std::move(kept);
      if (!matrixIsInHowellForm(out.constraints, component.bitWidth))
        out.constraints =
            howellize(std::move(out.constraints), component.bitWidth);
      return out;
    }

    std::vector<unsigned> order;
    order.reserve(totalCols);
    for (unsigned c : activeDrops)
      order.push_back(c);
    const unsigned dropCount = static_cast<unsigned>(activeDrops.size());
    std::vector<bool> isActDrop(totalCols, false);
    for (unsigned c : activeDrops)
      isActDrop[c] = true;
    for (unsigned col = 0; col < totalCols; ++col) {
      if (!isActDrop[col])
        order.push_back(col);
    }

    std::size_t remRows = 0;
    for (std::size_t r = 0; r < flat.numRows; ++r)
      if (!rowEliminated[r])
        ++remRows;

    FlatMatrix permuted(component.bitWidth, remRows, totalCols);
    std::size_t wr = 0;
    for (std::size_t r = 0; r < flat.numRows; ++r) {
      if (rowEliminated[r])
        continue;
      const std::uint64_t *src = flat.rowPtr(r);
      std::uint64_t *dst = permuted.rowPtr(wr++);
      for (unsigned newCol = 0; newCol < totalCols; ++newCol)
        dst[newCol] = src[order[newCol]];
    }

    ++cacheStats.normalizations;
    howellizeFlatUncached(permuted);
    FlatMatrix projected(component.bitWidth, 0, totalCols);
    projected.data.reserve(permuted.numRows * totalCols);
    for (std::size_t r = 0; r < permuted.numRows; ++r) {
      const std::uint64_t *src = permuted.rowPtr(r);
      const int lead = flatLeadingIndex(src, totalCols, 0);
      if (lead < 0 || static_cast<unsigned>(lead) < dropCount)
        continue;
      const std::size_t dstR = projected.appendZeroRow();
      std::uint64_t *dst = projected.rowPtr(dstR);
      for (unsigned newCol = dropCount; newCol < totalCols; ++newCol)
        dst[order[newCol]] = src[newCol];
    }
    ++cacheStats.normalizations;
    howellizeFlatUncached(projected);
    AffineRelationComponent out;
    out.bitWidth = component.bitWidth;
    out.constraints = fromFlatMatrix(projected);
    return out;
  }

  std::vector<bool> drop(totalCols, false);
  for (unsigned col : dropCols) {
    if (col < totalCols)
      drop[col] = true;
  }

  std::vector<unsigned> order;
  order.reserve(totalCols);
  for (unsigned col = 0; col < totalCols; ++col) {
    if (drop[col])
      order.push_back(col);
  }
  const unsigned dropCount = static_cast<unsigned>(order.size());
  for (unsigned col = 0; col < totalCols; ++col) {
    if (!drop[col])
      order.push_back(col);
  }

  Matrix permuted;
  permuted.reserve(component.constraints.size());
  for (const Row &row : component.constraints) {
    Row out = zeroRow(component.bitWidth, totalCols);
    for (unsigned newCol = 0; newCol < totalCols; ++newCol)
      out[newCol] = row[order[newCol]];
    permuted.push_back(std::move(out));
  }

  Matrix rows = howellize(std::move(permuted), component.bitWidth);
  Matrix projected;
  for (const Row &row : rows) {
    int lead = leadingIndex(row);
    if (lead < 0 || static_cast<unsigned>(lead) < dropCount)
      continue;

    Row expanded = zeroRow(component.bitWidth, totalCols);
    for (unsigned newCol = dropCount; newCol < totalCols; ++newCol)
      expanded[order[newCol]] = row[newCol];
    if (!isZeroRow(expanded))
      projected.push_back(std::move(expanded));
  }

  AffineRelationComponent out = component;
  out.constraints = howellize(std::move(projected), component.bitWidth);
  return out;
}

Matrix identityRows(unsigned bitWidth, unsigned cols) {
  Matrix rows;
  rows.reserve(cols);
  for (unsigned i = 0; i < cols; ++i) {
    Row row = zeroRow(bitWidth, cols);
    row[i] = llvm::APInt(bitWidth, 1);
    rows.push_back(std::move(row));
  }
  return rows;
}

Matrix zeroMatrix(unsigned bitWidth, unsigned rows, unsigned cols) {
  return Matrix(rows, zeroRow(bitWidth, cols));
}

Matrix identityMatrix(unsigned bitWidth, unsigned size) {
  return identityRows(bitWidth, size);
}

Matrix transposeMatrix(const Matrix &matrix, unsigned bitWidth, unsigned rows,
                       unsigned cols) {
  Matrix out = zeroMatrix(bitWidth, cols, rows);
  for (unsigned r = 0; r < rows; ++r) {
    for (unsigned c = 0; c < cols; ++c)
      out[c][r] = matrix[r][c];
  }
  return out;
}

Matrix multiplyMatrices(const Matrix &lhs, const Matrix &rhs,
                        unsigned bitWidth) {
  if (lhs.empty() || rhs.empty())
    return {};
  const unsigned rows = static_cast<unsigned>(lhs.size());
  const unsigned inner = static_cast<unsigned>(rhs.size());
  const unsigned cols = static_cast<unsigned>(rhs.front().size());
  Matrix out = zeroMatrix(bitWidth, rows, cols);
  for (unsigned r = 0; r < rows; ++r) {
    for (unsigned k = 0; k < inner; ++k) {
      if (lhs[r][k].isZero())
        continue;
      for (unsigned c = 0; c < cols; ++c)
        out[r][c] += lhs[r][k] * rhs[k][c];
    }
  }
  return out;
}

void swapRows(Matrix &matrix, unsigned lhs, unsigned rhs) {
  if (lhs != rhs)
    std::swap(matrix[lhs], matrix[rhs]);
}

void swapColumns(Matrix &matrix, unsigned lhs, unsigned rhs) {
  if (lhs == rhs)
    return;
  for (Row &row : matrix)
    std::swap(row[lhs], row[rhs]);
}

void scaleMatrixRow(Matrix &matrix, unsigned row, const llvm::APInt &factor) {
  scaleRow(matrix[row], factor);
}

void scaleMatrixColumn(Matrix &matrix, unsigned column,
                       const llvm::APInt &factor) {
  for (Row &row : matrix)
    row[column] *= factor;
}

void subtractMatrixRows(Matrix &matrix, unsigned row, unsigned pivot,
                        const llvm::APInt &factor) {
  subtractScaledRow(matrix[row], matrix[pivot], factor);
}

void subtractMatrixColumns(Matrix &matrix, unsigned column, unsigned pivot,
                           const llvm::APInt &factor) {
  for (Row &row : matrix)
    row[column] -= factor * row[pivot];
}

Matrix diagonalTorsionComplement(const Matrix &diagonal, unsigned bitWidth,
                                 unsigned rows, unsigned cols) {
  Matrix out;
  const unsigned pivots = std::min(rows, cols);
  for (unsigned i = 0; i < pivots; ++i) {
    unsigned pivotRank = rankOf(diagonal[i][i]);
    Row row = zeroRow(bitWidth, cols);
    if (pivotRank == bitWidth)
      row[i] = llvm::APInt(bitWidth, 1);
    else
      row[i] = llvm::APInt(bitWidth, 1) << (bitWidth - pivotRank);
    if (!isZeroRow(row))
      out.push_back(std::move(row));
  }
  for (unsigned c = rows; c < cols; ++c) {
    Row row = zeroRow(bitWidth, cols);
    row[c] = llvm::APInt(bitWidth, 1);
    out.push_back(std::move(row));
  }
  return howellize(std::move(out), bitWidth);
}

struct InternalDiagonalDecomposition {
  Matrix left;
  Matrix leftInverse;
  Matrix diagonal;
  Matrix right;
  Matrix rightInverse;
};

InternalDiagonalDecomposition diagonalize(Matrix input, unsigned bitWidth,
                                          unsigned rows, unsigned cols) {
  InternalDiagonalDecomposition out;
  Matrix rowOps = identityMatrix(bitWidth, rows);
  Matrix colOps = identityMatrix(bitWidth, cols);
  Matrix rowOpsInverse = identityMatrix(bitWidth, rows);
  Matrix colOpsInverse = identityMatrix(bitWidth, cols);
  out.diagonal = std::move(input);

  unsigned pivot = 0;
  while (pivot < rows && pivot < cols) {
    int bestRow = -1;
    int bestCol = -1;
    for (unsigned r = pivot; r < rows; ++r) {
      for (unsigned c = pivot; c < cols; ++c) {
        if (out.diagonal[r][c].isZero())
          continue;
        if (bestRow < 0 || rankOf(out.diagonal[r][c]) <
                               rankOf(out.diagonal[bestRow][bestCol])) {
          bestRow = static_cast<int>(r);
          bestCol = static_cast<int>(c);
        }
      }
    }
    if (bestRow < 0)
      break;

    swapRows(out.diagonal, pivot, static_cast<unsigned>(bestRow));
    swapRows(rowOps, pivot, static_cast<unsigned>(bestRow));
    swapColumns(rowOpsInverse, pivot, static_cast<unsigned>(bestRow));
    swapColumns(out.diagonal, pivot, static_cast<unsigned>(bestCol));
    swapColumns(colOps, pivot, static_cast<unsigned>(bestCol));
    swapRows(colOpsInverse, pivot, static_cast<unsigned>(bestCol));

    unsigned pivotRank = rankOf(out.diagonal[pivot][pivot]);
    llvm::APInt oddPart = out.diagonal[pivot][pivot].lshr(pivotRank);
    llvm::APInt invOdd = oddInverse(oddPart);
    scaleMatrixRow(out.diagonal, pivot, invOdd);
    scaleMatrixRow(rowOps, pivot, invOdd);
    scaleMatrixColumn(rowOpsInverse, pivot, oddPart);

    for (unsigned r = 0; r < rows; ++r) {
      if (r == pivot || out.diagonal[r][pivot].isZero())
        continue;
      llvm::APInt factor = out.diagonal[r][pivot].lshr(pivotRank);
      subtractMatrixRows(out.diagonal, r, pivot, factor);
      subtractMatrixRows(rowOps, r, pivot, factor);
      for (unsigned invRow = 0; invRow < rows; ++invRow)
        rowOpsInverse[invRow][pivot] += factor * rowOpsInverse[invRow][r];
    }

    for (unsigned c = 0; c < cols; ++c) {
      if (c == pivot || out.diagonal[pivot][c].isZero())
        continue;
      llvm::APInt factor = out.diagonal[pivot][c].lshr(pivotRank);
      subtractMatrixColumns(out.diagonal, c, pivot, factor);
      subtractMatrixColumns(colOps, c, pivot, factor);
      for (unsigned invCol = 0; invCol < cols; ++invCol)
        colOpsInverse[pivot][invCol] += factor * colOpsInverse[c][invCol];
    }

    ++pivot;
  }

  out.left = rowOpsInverse;
  out.leftInverse = rowOps;
  out.right = colOpsInverse;
  out.rightInverse = colOps;
  return out;
}

Row ksToAgOrder(const Row &row, unsigned vars) {
  Row out;
  out.reserve(row.size());
  out.push_back(row.back());
  out.insert(out.end(), row.begin(), row.begin() + 2 * vars);
  return out;
}

Row agToKsOrder(const Row &row, unsigned vars) {
  Row out;
  out.reserve(row.size());
  out.insert(out.end(), row.begin() + 1, row.begin() + 1 + 2 * vars);
  out.push_back(row.front());
  return out;
}

Matrix generatorsFromKSComponent(const AffineRelationComponent &component) {
  const unsigned bitWidth = component.bitWidth;
  const unsigned vars = numVarsFor(bitWidth);
  const unsigned cols = 2 * vars + 1;
  Matrix kernel =
      AffineRelationDomain::dualizePerp(component.constraints, bitWidth, cols);
  Matrix generators;
  generators.reserve(kernel.size());
  for (const Row &row : kernel) {
    Row agRow = ksToAgOrder(row, vars);
    if (!isZeroRow(agRow))
      generators.push_back(std::move(agRow));
  }
  return howellize(std::move(generators), bitWidth);
}

AffineRelationComponent constraintsFromAGRows(const Matrix &generators,
                                              unsigned bitWidth) {
  const unsigned vars = numVarsFor(bitWidth);
  const unsigned cols = 2 * vars + 1;
  Matrix ksRows;
  ksRows.reserve(generators.size());
  for (const Row &row : generators)
    ksRows.push_back(agToKsOrder(row, vars));

  AffineRelationComponent out;
  out.bitWidth = bitWidth;
  out.constraints = AffineRelationDomain::dualizePerp(ksRows, bitWidth, cols);
  return normalizeComponent(std::move(out));
}

Matrix havocPreStateAGRows(unsigned bitWidth) {
  const unsigned vars = numVarsFor(bitWidth);
  Matrix rows;
  Row constant = zeroRow(bitWidth, 2 * vars + 1);
  constant[0] = llvm::APInt(bitWidth, 1);
  rows.push_back(std::move(constant));
  for (unsigned i = 0; i < vars; ++i) {
    Row row = zeroRow(bitWidth, 2 * vars + 1);
    row[1 + i] = llvm::APInt(bitWidth, 1);
    rows.push_back(std::move(row));
  }
  return rows;
}

Matrix makeExplicitAGRows(Matrix rows, unsigned bitWidth) {
  const unsigned vars = numVarsFor(bitWidth);
  rows = howellize(std::move(rows), bitWidth);
  for (unsigned col = 1; col <= vars; ++col) {
    auto it = std::find_if(rows.begin(), rows.end(), [col](const Row &row) {
      return leadingIndex(row) == static_cast<int>(col);
    });
    if (it == rows.end())
      continue;
    unsigned leadRank = rankOf((*it)[col]);
    if (leadRank == 0 || leadRank >= bitWidth)
      continue;
    Row high = zeroRow(bitWidth, static_cast<unsigned>(it->size()));
    for (unsigned j = 0; j < it->size(); ++j)
      high[j] = (*it)[j].lshr(leadRank);
    rows.push_back(std::move(high));
    rows = howellize(std::move(rows), bitWidth);
  }

  Matrix padded;
  padded.reserve(std::max<size_t>(rows.size(), vars + 1));
  for (unsigned col = 0; col <= vars; ++col) {
    auto it = std::find_if(rows.begin(), rows.end(), [col](const Row &row) {
      return leadingIndex(row) == static_cast<int>(col);
    });
    if (it != rows.end())
      padded.push_back(*it);
    else
      padded.push_back(zeroRow(bitWidth, 2 * vars + 1));
  }
  for (const Row &row : rows) {
    int lead = leadingIndex(row);
    if (lead > static_cast<int>(vars))
      padded.push_back(row);
  }
  return howellize(std::move(padded), bitWidth);
}

std::vector<Matrix> shatterAGRows(Matrix rows, unsigned bitWidth) {
  const unsigned vars = numVarsFor(bitWidth);
  rows = howellize(std::move(rows), bitWidth);
  Matrix explicitRows = rows;
  if (explicitRows.size() < vars + 1)
    explicitRows = makeExplicitAGRows(std::move(explicitRows), bitWidth);

  Row baseAffine = zeroRow(bitWidth, 2 * vars + 1);
  for (const Row &row : explicitRows) {
    if (leadingIndex(row) == 0) {
      baseAffine = row;
      break;
    }
  }

  Matrix base(vars + 1, zeroRow(bitWidth, vars + 1));
  base[0][0] = llvm::APInt(bitWidth, 1);
  for (unsigned post = 0; post < vars; ++post)
    base[0][1 + post] = baseAffine[1 + vars + post];

  for (unsigned pre = 0; pre < vars; ++pre) {
    auto it = std::find_if(
        explicitRows.begin(), explicitRows.end(), [pre](const Row &row) {
          return leadingIndex(row) == static_cast<int>(1 + pre);
        });
    if (it == explicitRows.end())
      continue;
    for (unsigned post = 0; post < vars; ++post)
      base[1 + pre][1 + post] = (*it)[1 + vars + post];
  }

  std::vector<Matrix> transformers;
  transformers.push_back(std::move(base));
  for (const Row &row : explicitRows) {
    int lead = leadingIndex(row);
    if (lead < static_cast<int>(1 + vars))
      continue;
    Matrix extra(vars + 1, zeroRow(bitWidth, vars + 1));
    for (unsigned post = 0; post < vars; ++post)
      extra[0][1 + post] = row[1 + vars + post];
    if (!std::all_of(extra.front().begin(), extra.front().end(),
                     [](const llvm::APInt &entry) { return entry.isZero(); }))
      transformers.push_back(std::move(extra));
  }
  return transformers;
}

Matrix agRowsFromMOSTransformer(const Matrix &transformer, unsigned bitWidth) {
  const unsigned vars = numVarsFor(bitWidth);
  Matrix rows;
  Row constant = zeroRow(bitWidth, 2 * vars + 1);
  constant[0] = llvm::APInt(bitWidth, 1);
  for (unsigned post = 0; post < vars; ++post)
    constant[1 + vars + post] = transformer[0][1 + post];
  rows.push_back(std::move(constant));

  for (unsigned pre = 0; pre < vars; ++pre) {
    Row row = zeroRow(bitWidth, 2 * vars + 1);
    row[1 + pre] = llvm::APInt(bitWidth, 1);
    for (unsigned post = 0; post < vars; ++post)
      row[1 + vars + post] = transformer[1 + pre][1 + post];
    rows.push_back(std::move(row));
  }
  return rows;
}

bool rowInSpan(const Row &row, const Matrix &basis, unsigned bitWidth) {
  Matrix withRow = basis;
  withRow.push_back(row);
  return howellize(std::move(withRow), bitWidth) == howellize(basis, bitWidth);
}

Matrix residualRows(const Matrix &lhs, const Matrix &rhs, unsigned bitWidth) {
  Matrix span = howellize(rhs, bitWidth);
  Matrix residual;
  for (const Row &row : howellize(lhs, bitWidth)) {
    if (rowInSpan(row, span, bitWidth))
      continue;
    residual.push_back(row);
    span.push_back(row);
    span = howellize(std::move(span), bitWidth);
  }
  return howellize(std::move(residual), bitWidth);
}

} // namespace

bool AffineRelationComponent::operator==(
    const AffineRelationComponent &other) const {
  return bitWidth == other.bitWidth && constraints == other.constraints;
}

bool AffineRelation::operator==(const AffineRelation &other) const {
  return bottom == other.bottom && components == other.components;
}

bool AffineGeneratorRelation::operator==(
    const AffineGeneratorRelation &other) const {
  return relation == other.relation && generators == other.generators &&
         bottom == other.bottom && exact == other.exact;
}

bool AffineDiagonalDecomposition::operator==(
    const AffineDiagonalDecomposition &other) const {
  return bitWidth == other.bitWidth && left == other.left &&
         leftInverse == other.leftInverse && diagonal == other.diagonal &&
         right == other.right && rightInverse == other.rightInverse &&
         dual == other.dual && exact == other.exact;
}

bool MOSRelation::operator==(const MOSRelation &other) const {
  return relation == other.relation && transformers == other.transformers &&
         kind == other.kind && exact == other.exact;
}

void AffineRelationDomain::configure(
    const AffineRelationVocabulary *vocabulary) {
  normalizationCache.clear();
  compositionCache.clear();
  cachedIdentityWidth = 0;
  cachedIdentityComponent = {};
  cachedProjectDropCols.clear();
  cachedHasProjectDropCols = false;
  cacheStats = {};
  if (vocabulary) {
    Vocabulary = *vocabulary;
    HasVocabulary = true;
    ConfiguredBitWidth = 64;
    if (!Vocabulary.actualBitWidths.empty()) {
      auto It = Vocabulary.actualBitWidths.begin();
      const unsigned Width = It->second;
      bool Uniform = true;
      for (++It; It != Vocabulary.actualBitWidths.end(); ++It)
        Uniform = Uniform && It->second == Width;
      ConfiguredBitWidth = Uniform ? std::max(1u, Width) : 64u;
    }
    if (!Vocabulary.localValues.empty()) {
      const unsigned vars = static_cast<unsigned>(Vocabulary.values.size());
      std::unordered_set<const llvm::Value *> locals(
          Vocabulary.localValues.begin(), Vocabulary.localValues.end());
      for (unsigned idx = 0; idx < vars; ++idx) {
        if (locals.count(Vocabulary.values[idx])) {
          cachedProjectDropCols.push_back(idx);
          cachedProjectDropCols.push_back(vars + idx);
        }
      }
      cachedHasProjectDropCols = true;
    }
  } else {
    Vocabulary = {};
    HasVocabulary = false;
    ConfiguredBitWidth = 64;
  }
}

const AffineRelationVocabulary *AffineRelationDomain::getVocabulary() {
  return HasVocabulary ? &Vocabulary : nullptr;
}

void AffineRelationDomain::setCacheCapacity(std::size_t entries) {
  cacheCapacity = entries;
  normalizationCache.clear();
  compositionCache.clear();
  cachedIdentityWidth = 0;
  cachedIdentityComponent = {};
  cacheStats = {};
}

AffineCacheStatistics AffineRelationDomain::cacheStatistics() {
  return cacheStats;
}

ScopedAffineVocabulary::ScopedAffineVocabulary(
    const AffineRelationVocabulary &vocabulary) {
  if (const auto *current = AffineRelationDomain::getVocabulary())
    previous = *current;
  AffineRelationDomain::configure(&vocabulary);
}

ScopedAffineVocabulary::~ScopedAffineVocabulary() {
  AffineRelationDomain::configure(previous ? &*previous : nullptr);
}

bool AffineRelationDomain::isTrackedValue(const llvm::Value *value) {
  return HasVocabulary && Vocabulary.indices.count(value);
}

unsigned AffineRelationDomain::bitWidthOf(const llvm::Value *value) {
  auto it = Vocabulary.actualBitWidths.find(value);
  return it == Vocabulary.actualBitWidths.end() ? 0u : it->second;
}

unsigned AffineRelationDomain::componentBitWidth() {
  return ConfiguredBitWidth;
}

unsigned AffineRelationDomain::indexOf(const llvm::Value *value) {
  auto it = Vocabulary.indices.find(value);
  return it == Vocabulary.indices.end() ? 0u : it->second;
}

AffineRelationDomain::value_type AffineRelationDomain::zero() {
  value_type relation;
  relation.bottom = true;
  if (!HasVocabulary)
    return relation;
  relation.components.emplace(componentBitWidth(),
                              bottomComponent(componentBitWidth()));
  return relation;
}

AffineRelationDomain::value_type AffineRelationDomain::top() {
  value_type relation;
  if (!HasVocabulary)
    return relation;
  AffineRelationComponent component;
  component.bitWidth = componentBitWidth();
  relation.components.emplace(component.bitWidth, std::move(component));
  return relation;
}

AffineRelationDomain::value_type AffineRelationDomain::one() {
  return identity();
}

AffineRelationDomain::value_type AffineRelationDomain::identity() {
  value_type relation;
  if (!HasVocabulary)
    return relation;
  relation.identity = true;
  relation.components.emplace(componentBitWidth(),
                              makeIdentityComponent(componentBitWidth()));
  return relation;
}

AffineRelationDomain::value_type AffineRelationDomain::addStateConstraint(
    const value_type &relation, int64_t constant,
    const std::vector<std::pair<const llvm::Value *, int64_t>> &terms) {
  value_type out = relation;
  unsigned bitWidth = componentBitWidth();
  unsigned vars = numVarsFor(bitWidth);
  Row preRow = zeroRow(bitWidth, 2 * vars + 1);
  Row postRow = zeroRow(bitWidth, 2 * vars + 1);
  preRow.back() = -llvm::APInt(bitWidth, static_cast<uint64_t>(constant), true);
  postRow.back() =
      -llvm::APInt(bitWidth, static_cast<uint64_t>(constant), true);
  for (const auto &term : terms) {
    if (!isTrackedValue(term.first))
      return relation;
    unsigned idx = indexOf(term.first);
    llvm::APInt coeff(bitWidth, static_cast<uint64_t>(term.second), true);
    preRow[idx] += coeff;
    postRow[vars + idx] += coeff;
  }
  out.components[bitWidth].constraints.push_back(std::move(preRow));
  out.components[bitWidth].constraints.push_back(std::move(postRow));
  out.components[bitWidth] =
      normalizeComponent(std::move(out.components[bitWidth]));
  out.identity = false;
  return out;
}

AffineRelationDomain::value_type AffineRelationDomain::addPrecondition(
    const value_type &relation, const llvm::Value *value, int64_t constant) {
  if (!isTrackedValue(value))
    return relation;
  return addStateConstraint(relation, constant, {{value, 1}});
}

bool AffineRelationDomain::equal(const value_type &lhs, const value_type &rhs) {
  if (lhs.bottom && rhs.bottom)
    return true;
  if (lhs.bottom)
    return isBottom(rhs);
  if (rhs.bottom)
    return isBottom(lhs);
  if (lhs.identity && rhs.identity)
    return true;
  if (lhs.components.size() != rhs.components.size())
    return false;
  for (const auto &entry : lhs.components) {
    auto found = rhs.components.find(entry.first);
    if (found == rhs.components.end())
      return false;
    const auto &lc = entry.second;
    const auto &rc = found->second;
    if (lc.bitWidth != rc.bitWidth)
      return false;
    const auto lm = getValidMeta(lc);
    const auto rm = getValidMeta(rc);
    if (lm && rm) {
      if (lm->isBottom && rm->isBottom)
        continue;
      if (lm->isHowell && rm->isHowell) {
        if (lm->key == rm->key)
          continue;
        return false;
      }
      if (lm->key == rm->key)
        continue;
    } else if (lc.constraints == rc.constraints) {
      continue;
    }
    const bool lBot = lm ? lm->isBottom : componentIsBottom(lc);
    const bool rBot = rm ? rm->isBottom : componentIsBottom(rc);
    if (lBot && rBot)
      continue;
    const Matrix lNorm =
        (lm ? lm->isHowell : matrixIsInHowellForm(lc.constraints, lc.bitWidth))
            ? lc.constraints
            : normalizeComponent(lc).constraints;
    const Matrix rNorm =
        (rm ? rm->isHowell : matrixIsInHowellForm(rc.constraints, rc.bitWidth))
            ? rc.constraints
            : normalizeComponent(rc).constraints;
    if (lNorm != rNorm)
      return false;
  }
  return true;
}

bool AffineRelationDomain::isBottom(const value_type &relation) {
  if (relation.bottom)
    return true;
  if (relation.identity)
    return false;
  unsigned width = componentBitWidth();
  auto componentIt = relation.components.find(width);
  if (componentIt == relation.components.end())
    return false;
  if (auto m = getValidMeta(componentIt->second)) {
    if (m->isBottom)
      return true;
    if (m->isHowell)
      return false;
  }
  if (componentIsBottom(componentIt->second))
    return true;
  if (matrixIsInHowellForm(componentIt->second.constraints, width))
    return false;
  return componentIsBottom(normalizeComponent(componentIt->second));
}

bool AffineRelationDomain::contains(const value_type &lhs,
                                    const value_type &rhs) {
  if (isBottom(rhs))
    return true;
  if (isBottom(lhs))
    return isBottom(rhs);
  return equal(meet(lhs, rhs), rhs);
}

bool AffineRelationDomain::entails(const value_type &relation,
                                   const llvm::APInt &constant,
                                   const std::vector<AffineQueryTerm> &terms) {
  const unsigned width = componentBitWidth();
  const unsigned vars = numVarsFor(width);
  if (constant.getBitWidth() != width)
    throw std::invalid_argument("Affine query constant has incompatible width");
  Row row = zeroRow(width, 2 * vars + 1);
  row.back() = -constant;
  for (const auto &term : terms) {
    if (!isTrackedValue(term.value) || term.coefficient.getBitWidth() != width)
      throw std::invalid_argument(
          "Affine query has untracked value or incompatible width");
    const unsigned offset = term.side == AffineStateSide::Post ? vars : 0;
    row[offset + indexOf(term.value)] += term.coefficient;
  }
  if (isBottom(relation))
    return true;
  return rowInSpan(row, relation.components.at(width).constraints, width);
}

std::optional<llvm::APInt>
AffineRelationDomain::getConstant(const value_type &relation,
                                  const llvm::Value *value,
                                  AffineStateSide side) {
  if (!isTrackedValue(value) || isBottom(relation))
    return std::nullopt;
  const unsigned width = componentBitWidth();
  const unsigned vars = numVarsFor(width);
  const unsigned column =
      indexOf(value) + (side == AffineStateSide::Post ? vars : 0);
  const unsigned value_width = bitWidthOf(value) ? bitWidthOf(value) : width;
  std::vector<unsigned> drop;
  for (unsigned i = 0; i < 2 * vars; ++i)
    if (i != column)
      drop.push_back(i);
  const auto projected =
      projectAwayColumns(relation.components.at(width), drop, 2 * vars + 1);
  for (const auto &row : projected.constraints) {
    if (row[column].isZero())
      continue;
    const unsigned shift = rankOf(row[column]);
    if (width - shift < value_width)
      continue; // Only a congruence, not a unique LLVM value.
    const auto odd = row[column].lshr(shift);
    const auto result = (-row.back()).lshr(shift) * oddInverse(odd);
    return result.zextOrTrunc(value_width);
  }
  return std::nullopt;
}

void AffineRelationDomain::print(const value_type &relation,
                                 llvm::raw_ostream &out) {
  if (isBottom(relation)) {
    out << "false\n";
    return;
  }
  const unsigned width = componentBitWidth();
  const unsigned vars = numVarsFor(width);
  const auto &rows = relation.components.at(width).constraints;
  if (rows.empty()) {
    out << "true\n";
    return;
  }
  for (const auto &row : rows) {
    bool first = true;
    for (unsigned col = 0; col < 2 * vars; ++col) {
      if (row[col].isZero())
        continue;
      if (!first)
        out << " + ";
      first = false;
      out << row[col] << " * " << (col < vars ? "pre(" : "post(");
      Vocabulary.values[col % vars]->printAsOperand(out, false);
      out << ")";
    }
    if (first)
      out << "0";
    out << " = " << -row.back() << " (mod 2^" << width << ")\n";
  }
}

AffineRelationDomain::value_type AffineRelationDomain::parallelAssign(
    const std::vector<std::pair<const llvm::Value *, value_type>>
        &assignments) {
  if (assignments.empty())
    return identity();
  const unsigned width = componentBitWidth();
  const unsigned vars = numVarsFor(width);
  std::unordered_set<unsigned> destinations;
  for (const auto &assignment : assignments) {
    if (!isTrackedValue(assignment.first) ||
        !destinations.insert(indexOf(assignment.first)).second)
      throw std::invalid_argument(
          "Parallel assignment has invalid or duplicate destination");
  }
  auto result = identity();
  std::vector<unsigned> writes;
  for (unsigned dest : destinations)
    writes.push_back(vars + dest);
  auto &component = result.components.at(width);
  component = projectAwayColumns(component, writes, 2 * vars + 1);
  result.identity = false;
  for (const auto &assignment : assignments) {
    if (isBottom(assignment.second))
      return zero();
    std::vector<unsigned> drop;
    for (unsigned i = 0; i < vars; ++i)
      if (i != indexOf(assignment.first))
        drop.push_back(vars + i);
    auto projected = projectAwayColumns(assignment.second.components.at(width),
                                        drop, 2 * vars + 1);
    component.constraints.insert(component.constraints.end(),
                                 projected.constraints.begin(),
                                 projected.constraints.end());
  }
  component = normalizeComponent(std::move(component));
  return result;
}

AffineExpressionPrecondition AffineRelationDomain::expressionPrecondition(
    const value_type &relation, const llvm::APInt &constant,
    const std::vector<AffineQueryTerm> &terms) {
  // Validate using the equation query; no solver or LLVM transfer is involved.
  (void)entails(zero(), constant, terms);
  AffineExpressionPrecondition result;
  const unsigned width = componentBitWidth();
  const unsigned vars = numVarsFor(width);
  result.constant = llvm::APInt(width, 0);
  result.condition = zero();
  if (isBottom(relation)) {
    result.status = AffineExpressionPrecondition::Status::Unreachable;
    return result;
  }
  // Eliminate post variables from [post | expression | pre | constant].
  Matrix rows;
  for (const auto &row : relation.components.at(width).constraints) {
    Row lifted = zeroRow(width, 2 * vars + 2);
    for (unsigned i = 0; i < vars; ++i) {
      lifted[i] = row[vars + i];
      lifted[vars + 1 + i] = row[i];
    }
    lifted.back() = row.back();
    rows.push_back(std::move(lifted));
  }
  Row expression = zeroRow(width, 2 * vars + 2);
  expression[vars] = llvm::APInt(width, 1);
  expression.back() = -constant;
  for (const auto &term : terms) {
    unsigned col = indexOf(term.value);
    if (term.side == AffineStateSide::Pre)
      col += vars + 1;
    expression[col] -= term.coefficient;
  }
  rows.push_back(std::move(expression));
  rows = howellize(std::move(rows), width);
  result.condition = top();
  for (const auto &row : rows) {
    int lead = leadingIndex(row);
    if (lead < 0 || static_cast<unsigned>(lead) < vars)
      continue;
    if (row[vars][0]) {
      auto inverse = oddInverse(row[vars]);
      result.constant = -row.back() * inverse;
      for (unsigned i = 0; i < vars; ++i) {
        auto coefficient = -row[vars + 1 + i] * inverse;
        if (!coefficient.isZero())
          result.terms.emplace_back(Vocabulary.values[i],
                                    std::move(coefficient));
      }
      result.status = AffineExpressionPrecondition::Status::Exact;
    }
  }
  // For Unknown, retain the feasible-input predicate as well (eliminate the
  // expression instead of silently dropping its non-invertible equation).
  std::vector<unsigned> outputs;
  for (unsigned i = 0; i < vars; ++i)
    outputs.push_back(vars + i);
  result.condition.components.at(width) =
      projectAwayColumns(relation.components.at(width), outputs, 2 * vars + 1);
  return result;
}

AffineRelationDomain::value_type
AffineRelationDomain::meet(const value_type &lhs, const value_type &rhs) {
  if (lhs.bottom || rhs.bottom)
    return zero();
  value_type out;
  unsigned width = componentBitWidth();
  out.components.emplace(
      width, meetComponent(lhs.components.at(width), rhs.components.at(width)));
  return out;
}

AffineRelationDomain::value_type
AffineRelationDomain::combine(const value_type &lhs, const value_type &rhs) {
  if (lhs.bottom)
    return rhs;
  if (rhs.bottom)
    return lhs;
  if (lhs.identity && rhs.identity)
    return lhs;
  value_type out;
  unsigned width = componentBitWidth();
  out.components.emplace(
      width, joinComponent(lhs.components.at(width), rhs.components.at(width)));
  return out;
}

AffineRelationDomain::value_type
AffineRelationDomain::ndetCombine(const value_type &lhs,
                                  const value_type &rhs) {
  return combine(lhs, rhs);
}

AffineRelationDomain::value_type
AffineRelationDomain::condCombine(bool phi, const value_type &t,
                                  const value_type &e) {
  return phi ? t : e;
}

AffineRelationDomain::value_type
AffineRelationDomain::extend(const value_type &outer, const value_type &inner) {
  if (outer.bottom || inner.bottom)
    return zero();
  if (outer.identity)
    return inner;
  if (inner.identity)
    return outer;
  if (isBottom(outer) || isBottom(inner))
    return zero();
  value_type out;
  unsigned width = componentBitWidth();
  ++cacheStats.compositions;
  const auto &outerComp = outer.components.at(width);
  const auto &innerComp = inner.components.at(width);
  CompositionKey key;
  if (cacheCapacity) {
    if (auto om = getValidMeta(outerComp))
      key.outer = om->key;
    else
      key.outer = makeSparseKey(outerComp.constraints, width);
    if (auto im = getValidMeta(innerComp))
      key.inner = im->key;
    else
      key.inner = makeSparseKey(innerComp.constraints, width);
    key.hash = static_cast<std::size_t>(
        mixHash64(key.outer.hash, key.inner.hash));
    auto found = compositionCache.find(key);
    if (found != compositionCache.end()) {
      ++cacheStats.compositionHits;
      if (componentIsBottom(found->second))
        return zero();
      out.components.emplace(width, found->second);
      return out;
    }
  }
  auto component = composeComponent(outerComp, innerComp);
  if (cacheCapacity) {
    if (compositionCache.size() >= cacheCapacity)
      compositionCache.clear();
    compositionCache.emplace(std::move(key), component);
  }
  if (componentIsBottom(component))
    return zero();
  out.components.emplace(width, std::move(component));
  return out;
}

AffineRelationDomain::value_type
AffineRelationDomain::extend_lin(const value_type &outer,
                                 const value_type &inner) {
  return extend(outer, inner);
}

AffineRelationDomain::value_type
AffineRelationDomain::subtract(const value_type &lhs, const value_type &rhs) {
  if (isBottom(lhs) || isBottom(rhs))
    return lhs;

  AffineGeneratorRelation lhsAG = toAffineGenerator(lhs);
  AffineGeneratorRelation rhsAG = toAffineGenerator(rhs);
  AffineGeneratorRelation residual;
  residual.exact = lhsAG.exact && rhsAG.exact;

  bool hasResidual = false;
  for (const auto &component : lhsAG.generators) {
    auto rhsIt = rhsAG.generators.find(component.first);
    const Matrix empty;
    Matrix rows =
        residualRows(component.second,
                     rhsIt == rhsAG.generators.end() ? empty : rhsIt->second,
                     component.first);
    if (!rows.empty()) {
      residual.generators.emplace(component.first, std::move(rows));
      hasResidual = true;
    }
  }

  if (!hasResidual)
    return zero();
  residual.relation = fromAffineGenerator(residual);
  return residual.relation;
}

AffineRelationDomain::value_type
AffineRelationDomain::project(const value_type &relation) {
  const auto *vocab = getVocabulary();
  if (!vocab || vocab->localValues.empty() || relation.bottom ||
      relation.identity)
    return relation;

  if (cachedHasProjectDropCols) {
    if (cachedProjectDropCols.empty())
      return relation;
    unsigned bitWidth = componentBitWidth();
    unsigned vars = numVarsFor(bitWidth);
    value_type out = relation;
    out.identity = false;
    out.components[bitWidth] = projectAwayColumns(
        out.components.at(bitWidth), cachedProjectDropCols, 2 * vars + 1);
    return out;
  }

  std::unordered_set<const llvm::Value *> locals(vocab->localValues.begin(),
                                                 vocab->localValues.end());
  std::vector<const llvm::Value *> keepValues;
  keepValues.reserve(vocab->values.size());
  for (const llvm::Value *value : vocab->values) {
    if (!locals.count(value))
      keepValues.push_back(value);
  }
  return projectOnto(relation, keepValues);
}

AffineRelationDomain::value_type
AffineRelationDomain::makeForget(const llvm::Value *dest) {
  value_type relation = identity();
  if (!isTrackedValue(dest))
    return relation;
  unsigned bitWidth = componentBitWidth();
  unsigned vars = numVarsFor(bitWidth);
  unsigned idx = indexOf(dest);
  auto &comp = relation.components[bitWidth];
  auto &rows = comp.constraints;
  if (rows.size() == vars && idx < rows.size() && rows[idx][idx].isOne() &&
      rows[idx][idx + vars].isAllOnes()) {
    rows.erase(rows.begin() + static_cast<std::ptrdiff_t>(idx));
    if (bitWidth <= 64 && comp.meta && comp.meta->numRows == vars &&
        idx < comp.meta->rows.size()) {
      auto newSparse = comp.meta->rows;
      newSparse.erase(newSparse.begin() + static_cast<std::ptrdiff_t>(idx));
      comp.meta = buildMetaFromSparseRows(bitWidth, 2 * vars + 1,
                                          std::move(newSparse), true, true,
                                          comp.constraints);
    } else {
      comp.meta.reset();
    }
    relation.identity = false;
    return relation;
  }
  rows.erase(
      std::remove_if(
          rows.begin(), rows.end(),
          [idx, vars](const Row &row) {
            return row[idx].isOne() && row[idx + vars].isAllOnes();
          }),
      rows.end());
  relation.components[bitWidth] =
      normalizeComponent(std::move(relation.components[bitWidth]));
  relation.identity = false;
  return relation;
}

AffineRelationDomain::value_type
AffineRelationDomain::havoc(const value_type &relation,
                            const llvm::Value *value) {
  return havoc(relation, std::vector<const llvm::Value *>{value});
}

AffineRelationDomain::value_type
AffineRelationDomain::havoc(const value_type &relation,
                            const std::vector<const llvm::Value *> &values) {
  if (relation.bottom)
    return relation;
  unsigned bitWidth = componentBitWidth();
  unsigned vars = numVarsFor(bitWidth);
  std::vector<unsigned> dropCols;
  dropCols.reserve(values.size() * 2);
  for (const llvm::Value *value : values) {
    if (!isTrackedValue(value))
      continue;
    unsigned idx = indexOf(value);
    dropCols.push_back(idx);
    dropCols.push_back(vars + idx);
  }
  if (dropCols.empty())
    return relation;

  value_type out = relation;
  out.identity = false;
  out.components[bitWidth] =
      projectAwayColumns(out.components.at(bitWidth), dropCols, 2 * vars + 1);
  out.components[bitWidth] =
      normalizeComponent(std::move(out.components[bitWidth]));
  return out;
}

AffineRelationDomain::value_type AffineRelationDomain::projectOnto(
    const value_type &relation,
    const std::vector<const llvm::Value *> &keepValues) {
  if (relation.bottom)
    return relation;
  unsigned bitWidth = componentBitWidth();
  unsigned vars = numVarsFor(bitWidth);
  std::vector<bool> keep(vars, false);
  for (const llvm::Value *value : keepValues) {
    if (isTrackedValue(value))
      keep[indexOf(value)] = true;
  }

  std::vector<unsigned> dropCols;
  for (unsigned idx = 0; idx < vars; ++idx) {
    if (keep[idx])
      continue;
    dropCols.push_back(idx);
    dropCols.push_back(vars + idx);
  }
  if (dropCols.empty())
    return relation;

  value_type out = relation;
  out.identity = false;
  out.components[bitWidth] =
      projectAwayColumns(out.components.at(bitWidth), dropCols, 2 * vars + 1);
  out.components[bitWidth] =
      normalizeComponent(std::move(out.components[bitWidth]));
  return out;
}

AffineRelationDomain::value_type AffineRelationDomain::mergePreservingLocals(
    const value_type &callSite, const value_type &calleeExit,
    const std::vector<const llvm::Value *> &locals) {
  if (callSite.bottom || calleeExit.bottom)
    return zero();
  if (calleeExit.identity)
    return callSite;

  unsigned bitWidth = componentBitWidth();
  unsigned vars = numVarsFor(bitWidth);
  const auto &comp = calleeExit.components.at(bitWidth);
  const auto &rows = comp.constraints;

  std::vector<unsigned> postLocalCols;
  std::vector<unsigned> restoreIdxs;
  postLocalCols.reserve(locals.size());
  restoreIdxs.reserve(locals.size());

  if (bitWidth <= 64 && vars > 0) {
    if (auto cm = getValidMeta(comp)) {
      if (cm->varRoles.size() == vars && cm->rows.size() == rows.size()) {
        // Track nonzero row hits per post-local column directly from sparse meta.
        std::vector<unsigned> postHits(vars, 0);
        for (const auto &sr : cm->rows) {
          for (const auto &kv : sr.entries) {
            if (kv.first >= vars && kv.first < 2 * vars)
              ++postHits[kv.first - vars];
          }
        }
        for (const llvm::Value *local : locals) {
          if (!isTrackedValue(local))
            continue;
          const unsigned idx = indexOf(local);
          if (cm->varRoles[idx] == VarRole::InertId)
            continue;
          if (postHits[idx] > 0)
            postLocalCols.push_back(vars + idx);
          restoreIdxs.push_back(idx);
        }
        goto apply_merge_locals;
      }
    }
  }
  if (bitWidth <= 64 && vars > 0 && !rows.empty() &&
      rows.front().size() == 2 * static_cast<std::size_t>(vars) + 1) {
    const std::uint64_t mask = maskForBitWidth(bitWidth);
    const std::uint64_t negOne = (~std::uint64_t{0}) & mask;
    std::vector<unsigned> colHits(2 * vars, 0);
    std::vector<int> rowOfId(vars, -1);
    for (std::size_t r = 0; r < rows.size(); ++r) {
      const Row &row = rows[r];
      int nz1 = -1, nz2 = -1, nzCount = 0;
      for (std::size_t c = 0; c < 2 * static_cast<std::size_t>(vars) + 1;
           ++c) {
        if ((row[c].getZExtValue() & mask) == 0)
          continue;
        if (c < 2 * vars)
          ++colHits[c];
        if (nzCount == 0)
          nz1 = static_cast<int>(c);
        else if (nzCount == 1)
          nz2 = static_cast<int>(c);
        ++nzCount;
      }
      if (nzCount == 2 && nz1 >= 0 && static_cast<unsigned>(nz1) < vars &&
          nz2 == nz1 + static_cast<int>(vars) &&
          (row[nz1].getZExtValue() & mask) == 1 &&
          (row[nz2].getZExtValue() & mask) == negOne) {
        rowOfId[nz1] = static_cast<int>(r);
      }
    }
    for (const llvm::Value *local : locals) {
      if (!isTrackedValue(local))
        continue;
      const unsigned idx = indexOf(local);
      if (colHits[idx] == 1 && colHits[vars + idx] == 1 && rowOfId[idx] >= 0)
        continue; // Already an isolated identity x_k - x'_k = 0 in calleeExit.
      if (colHits[vars + idx] > 0)
        postLocalCols.push_back(vars + idx);
      restoreIdxs.push_back(idx);
    }
  } else {
    for (const llvm::Value *local : locals) {
      if (!isTrackedValue(local))
        continue;
      const unsigned idx = indexOf(local);
      postLocalCols.push_back(vars + idx);
      restoreIdxs.push_back(idx);
    }
  }

apply_merge_locals:
  if (postLocalCols.empty() && restoreIdxs.empty())
    return extend(calleeExit, callSite);

  value_type adjusted = calleeExit;
  adjusted.identity = false;
  if (!postLocalCols.empty()) {
    adjusted.components[bitWidth] = projectAwayColumns(
        adjusted.components.at(bitWidth), postLocalCols, 2 * vars + 1);
  }

  auto &component = adjusted.components[bitWidth];
  for (const unsigned idx : restoreIdxs) {
    Row row = zeroRow(bitWidth, 2 * vars + 1);
    row[idx] = llvm::APInt(bitWidth, 1);
    row[vars + idx] = llvm::APInt(bitWidth, -1, true);
    component.constraints.push_back(std::move(row));
  }
  adjusted.components[bitWidth] =
      normalizeComponent(std::move(adjusted.components[bitWidth]));
  return extend(adjusted, callSite);
}

llvm::APInt AffineRelationDomain::size(const value_type &relation) {
  unsigned bitWidth = componentBitWidth();
  unsigned vars = numVarsFor(bitWidth);
  unsigned valueVars = 2 * vars;
  unsigned resultBits = std::max(1u, bitWidth * valueVars + 1);
  if (relation.bottom)
    return llvm::APInt(resultBits, 0);

  auto componentIt = relation.components.find(bitWidth);
  if (componentIt == relation.components.end())
    return llvm::APInt(resultBits, 0);
  if (componentIsBottom(componentIt->second))
    return llvm::APInt(resultBits, 0);

  Matrix rows = howellize(componentIt->second.constraints, bitWidth);
  std::vector<bool> hasLead(valueVars, false);
  unsigned exponent = 0;
  for (const Row &row : rows) {
    int lead = leadingIndex(row);
    if (lead < 0)
      continue;
    if (static_cast<unsigned>(lead) >= valueVars)
      continue;
    hasLead[lead] = true;
    exponent += rankOf(row[lead]);
  }
  for (unsigned col = 0; col < valueVars; ++col) {
    if (!hasLead[col])
      exponent += bitWidth;
  }

  llvm::APInt out(resultBits, 1);
  out <<= exponent;
  return out;
}

AffineRelationDomain::value_type AffineRelationDomain::makeAffineAssignment(
    const llvm::Value *dest, int64_t constant,
    const std::vector<std::pair<const llvm::Value *, int64_t>> &terms) {
  if (!isTrackedValue(dest))
    return identity();
  unsigned bitWidth = componentBitWidth();
  unsigned vars = numVarsFor(bitWidth);
  unsigned destIdx = indexOf(dest);
  for (const auto &term : terms) {
    if (!isTrackedValue(term.first))
      return makeForget(dest);
  }
  if (bitWidth <= 64 && vars > 0) {
    const std::uint64_t mask = maskForBitWidth(bitWidth);
    std::vector<unsigned> activeVars;
    activeVars.reserve(1 + terms.size());
    activeVars.push_back(destIdx);
    for (const auto &term : terms)
      activeVars.push_back(indexOf(term.first));
    std::sort(activeVars.begin(), activeVars.end());
    activeVars.erase(std::unique(activeVars.begin(), activeVars.end()),
                     activeVars.end());

    const std::size_t m = activeVars.size();
    auto findAct = [&](unsigned v) -> std::size_t {
      return static_cast<std::size_t>(
          std::lower_bound(activeVars.begin(), activeVars.end(), v) -
          activeVars.begin());
    };
    const std::uint64_t negOne = (~std::uint64_t{0}) & mask;
    FlatMatrix flat(bitWidth, m, 2 * m + 1);
    std::size_t rIdx = 0;
    for (std::size_t i = 0; i < m; ++i) {
      if (activeVars[i] == destIdx)
        continue;
      std::uint64_t *r = flat.rowPtr(rIdx++);
      r[i] = 1;
      r[m + i] = negOne;
    }
    {
      std::uint64_t *r = flat.rowPtr(rIdx++);
      r[m + findAct(destIdx)] = 1;
      r[2 * m] = (0 - static_cast<std::uint64_t>(constant)) & mask;
      for (const auto &term : terms) {
        const std::size_t aIdx = findAct(indexOf(term.first));
        r[aIdx] = (r[aIdx] - static_cast<std::uint64_t>(term.second)) & mask;
      }
    }
    ++cacheStats.normalizations;
    howellizeFlatUncached(flat);
    std::vector<VarRole> roles(vars, VarRole::InertId);
    for (unsigned v : activeVars)
      roles[v] = VarRole::Active;
    value_type relation;
    relation.components.emplace(
        bitWidth, expandFlatWithInert(flat, vars, activeVars, roles, bitWidth));
    return relation;
  }

  value_type relation = makeForget(dest);
  Row row = zeroRow(bitWidth, 2 * vars + 1);
  row[vars + destIdx] = llvm::APInt(bitWidth, 1);
  row.back() = -llvm::APInt(bitWidth, static_cast<uint64_t>(constant), true);
  for (const auto &term : terms) {
    row[indexOf(term.first)] -=
        llvm::APInt(bitWidth, static_cast<uint64_t>(term.second), true);
  }
  relation.components[bitWidth].constraints.push_back(std::move(row));
  relation.components[bitWidth] =
      normalizeComponent(std::move(relation.components[bitWidth]));
  return relation;
}

AffineRelationDomain::value_type
AffineRelationDomain::makeAffineCongruenceAssignment(
    const llvm::Value *dest, unsigned modulusBits, int64_t constant,
    const std::vector<std::pair<const llvm::Value *, int64_t>> &terms) {
  if (!isTrackedValue(dest))
    return identity();

  unsigned bitWidth = componentBitWidth();
  if (modulusBits >= bitWidth)
    return makeAffineAssignment(dest, constant, terms);

  if (modulusBits == 0)
    return makeForget(dest);

  unsigned vars = numVarsFor(bitWidth);
  unsigned destIdx = indexOf(dest);
  for (const auto &term : terms) {
    if (!isTrackedValue(term.first))
      return makeForget(dest);
  }

  if (bitWidth <= 64 && vars > 0) {
    const std::uint64_t mask = maskForBitWidth(bitWidth);
    const std::uint64_t scale =
        (std::uint64_t{1} << (bitWidth - modulusBits)) & mask;
    std::vector<unsigned> activeVars;
    activeVars.reserve(1 + terms.size());
    activeVars.push_back(destIdx);
    for (const auto &term : terms)
      activeVars.push_back(indexOf(term.first));
    std::sort(activeVars.begin(), activeVars.end());
    activeVars.erase(std::unique(activeVars.begin(), activeVars.end()),
                     activeVars.end());

    const std::size_t m = activeVars.size();
    auto findAct = [&](unsigned v) -> std::size_t {
      return static_cast<std::size_t>(
          std::lower_bound(activeVars.begin(), activeVars.end(), v) -
          activeVars.begin());
    };
    const std::uint64_t negOne = (~std::uint64_t{0}) & mask;
    FlatMatrix flat(bitWidth, m, 2 * m + 1);
    std::size_t rIdx = 0;
    for (std::size_t i = 0; i < m; ++i) {
      if (activeVars[i] == destIdx)
        continue;
      std::uint64_t *r = flat.rowPtr(rIdx++);
      r[i] = 1;
      r[m + i] = negOne;
    }
    {
      std::uint64_t *r = flat.rowPtr(rIdx++);
      r[m + findAct(destIdx)] = scale;
      r[2 * m] =
          ((0 - static_cast<std::uint64_t>(constant)) * scale) & mask;
      for (const auto &term : terms) {
        const std::size_t aIdx = findAct(indexOf(term.first));
        r[aIdx] =
            (r[aIdx] - static_cast<std::uint64_t>(term.second) * scale) & mask;
      }
    }
    ++cacheStats.normalizations;
    howellizeFlatUncached(flat);
    std::vector<VarRole> roles(vars, VarRole::InertId);
    for (unsigned v : activeVars)
      roles[v] = VarRole::Active;
    value_type relation;
    relation.components.emplace(
        bitWidth, expandFlatWithInert(flat, vars, activeVars, roles, bitWidth));
    return relation;
  }

  value_type relation = makeForget(dest);
  llvm::APInt scale(bitWidth, 1);
  scale <<= (bitWidth - modulusBits);

  Row row = zeroRow(bitWidth, 2 * vars + 1);
  row[vars + destIdx] = scale;
  row.back() =
      -llvm::APInt(bitWidth, static_cast<uint64_t>(constant), true) * scale;
  for (const auto &term : terms) {
    row[indexOf(term.first)] -=
        llvm::APInt(bitWidth, static_cast<uint64_t>(term.second), true) *
        scale;
  }

  relation.components[bitWidth].constraints.push_back(std::move(row));
  relation.components[bitWidth] =
      normalizeComponent(std::move(relation.components[bitWidth]));
  return relation;
}

AffineGeneratorRelation
AffineRelationDomain::toAffineGenerator(const value_type &relation) {
  AffineGeneratorRelation out;
  out.relation = relation;
  out.bottom = isBottom(relation);
  out.exact = true;
  if (out.bottom)
    return out;

  for (const auto &component : relation.components) {
    out.generators[component.first] =
        generatorsFromKSComponent(component.second);
  }
  return out;
}

AffineRelationDomain::value_type AffineRelationDomain::fromAffineGenerator(
    const AffineGeneratorRelation &relation) {
  if (relation.bottom)
    return zero();
  if (relation.generators.empty())
    return relation.relation;

  value_type out;
  for (const auto &component : relation.generators) {
    out.components.emplace(
        component.first,
        constraintsFromAGRows(component.second, component.first));
  }
  return out;
}

AffineGeneratorRelation
AffineRelationDomain::joinAffineGenerators(const AffineGeneratorRelation &lhs,
                                           const AffineGeneratorRelation &rhs) {
  if (lhs.bottom)
    return rhs;
  if (rhs.bottom)
    return lhs;

  AffineGeneratorRelation out;
  out.generators = lhs.generators;
  for (const auto &component : rhs.generators) {
    auto &rows = out.generators[component.first];
    rows.insert(rows.end(), component.second.begin(), component.second.end());
    rows = howellize(std::move(rows), component.first);
  }
  out.relation = fromAffineGenerator(out);
  out.exact = lhs.exact && rhs.exact;
  return out;
}

AffineDiagonalDecomposition
AffineRelationDomain::diagonalDecompose(const AffineMatrix &matrix,
                                        unsigned bitWidth) {
  const unsigned rows = static_cast<unsigned>(matrix.size());
  const unsigned cols =
      matrix.empty() ? 0u : static_cast<unsigned>(matrix.front().size());
  AffineDiagonalDecomposition out;
  out.bitWidth = bitWidth;
  if (cols == 0) {
    out.left = identityMatrix(bitWidth, rows);
    out.leftInverse = identityMatrix(bitWidth, rows);
    out.right = {};
    out.rightInverse = {};
    out.diagonal = matrix;
    out.dual = {};
    out.exact = true;
    return out;
  }

  InternalDiagonalDecomposition decomposition =
      diagonalize(matrix, bitWidth, rows, cols);
  Matrix diagonalDual =
      diagonalTorsionComplement(decomposition.diagonal, bitWidth, rows, cols);
  Matrix rightInverseTranspose =
      transposeMatrix(decomposition.rightInverse, bitWidth, cols, cols);

  out.left = std::move(decomposition.left);
  out.leftInverse = std::move(decomposition.leftInverse);
  out.diagonal = std::move(decomposition.diagonal);
  out.right = std::move(decomposition.right);
  out.rightInverse = std::move(decomposition.rightInverse);
  out.dual =
      howellize(multiplyMatrices(diagonalDual, rightInverseTranspose, bitWidth),
                bitWidth);
  out.exact = true;
  return out;
}

AffineMatrix AffineRelationDomain::dualizePerp(const AffineMatrix &matrix,
                                               unsigned bitWidth,
                                               unsigned columns) {
  if (matrix.empty())
    return identityRows(bitWidth, columns);

  InternalDiagonalDecomposition decomposition = diagonalize(
      matrix, bitWidth, static_cast<unsigned>(matrix.size()), columns);
  Matrix diagonalDual =
      diagonalTorsionComplement(decomposition.diagonal, bitWidth,
                                static_cast<unsigned>(matrix.size()), columns);
  Matrix rightInverseTranspose =
      transposeMatrix(decomposition.rightInverse, bitWidth, columns, columns);
  Matrix dual = multiplyMatrices(diagonalDual, rightInverseTranspose, bitWidth);
  return howellize(std::move(dual), bitWidth);
}

MOSRelation AffineRelationDomain::toMOS(const value_type &relation) {
  MOSRelation out;
  out.kind = MOSRelation::ConversionKind::Direct;
  AffineGeneratorRelation ag = toAffineGenerator(relation);
  if (ag.bottom) {
    out.relation = zero();
    out.exact = true;
    return out;
  }

  for (const auto &component : ag.generators) {
    out.transformers[component.first] =
        shatterAGRows(component.second, component.first);
  }
  out.relation = fromMOS(out);
  out.exact = true;
  return out;
}

MOSRelation AffineRelationDomain::toMOSWithHavocedPreStateGuards(
    const value_type &relation) {
  MOSRelation out;
  out.kind = MOSRelation::ConversionKind::HavocPreStateGuards;
  AffineGeneratorRelation ag = toAffineGenerator(relation);
  if (ag.bottom) {
    out.relation = zero();
    out.exact = true;
    return out;
  }

  for (const auto &component : ag.generators) {
    Matrix rows = component.second;
    Matrix havocRows = havocPreStateAGRows(component.first);
    rows.insert(rows.end(), havocRows.begin(), havocRows.end());
    rows = howellize(std::move(rows), component.first);
    out.transformers[component.first] =
        shatterAGRows(std::move(rows), component.first);
  }
  out.relation = fromMOS(out);
  out.exact = true;
  return out;
}

MOSRelation
AffineRelationDomain::toMOSWithMakeExplicit(const value_type &relation) {
  MOSRelation out;
  out.kind = MOSRelation::ConversionKind::MakeExplicit;
  AffineGeneratorRelation ag = toAffineGenerator(relation);
  if (ag.bottom) {
    out.relation = zero();
    out.exact = true;
    return out;
  }

  for (const auto &component : ag.generators) {
    Matrix rows = makeExplicitAGRows(component.second, component.first);
    out.transformers[component.first] =
        shatterAGRows(std::move(rows), component.first);
  }
  out.relation = fromMOS(out);
  out.exact = true;
  return out;
}

AffineRelationDomain::value_type
AffineRelationDomain::fromMOS(const MOSRelation &relation) {
  if (relation.transformers.empty())
    return relation.relation;

  AffineGeneratorRelation ag;
  for (const auto &component : relation.transformers) {
    Matrix rows;
    for (const Matrix &transformer : component.second) {
      Matrix transformerRows =
          agRowsFromMOSTransformer(transformer, component.first);
      rows.insert(rows.end(), transformerRows.begin(), transformerRows.end());
    }
    ag.generators[component.first] =
        howellize(std::move(rows), component.first);
  }
  ag.relation = relation.relation;
  ag.exact = relation.exact;
  return fromAffineGenerator(ag);
}

MOSRelation AffineRelationDomain::joinMOS(const MOSRelation &lhs,
                                          const MOSRelation &rhs) {
  MOSRelation out;
  out.transformers = lhs.transformers;
  for (const auto &component : rhs.transformers) {
    auto &transformers = out.transformers[component.first];
    transformers.insert(transformers.end(), component.second.begin(),
                        component.second.end());
  }
  out.relation = out.transformers.empty() ? combine(lhs.relation, rhs.relation)
                                          : fromMOS(out);
  out.kind =
      lhs.kind == rhs.kind ? lhs.kind : MOSRelation::ConversionKind::Direct;
  out.exact = lhs.exact && rhs.exact;
  return out;
}

} // namespace elimination
