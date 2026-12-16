#pragma once

#include <string>

namespace lotus {

/**
 * @brief Configuration for alias analysis implementation
 *
 * This struct provides a type-safe, extensible way to configure which
 * alias analysis to use and how it should behave. It replaces the old
 * flat enum approach with a structured configuration.
 */
struct AAConfig {
  /**
   * @brief Alias analysis implementation/algorithm
   */
  enum class Implementation {
    // SparrowAA: Andersen-style inclusion-based analysis
    SparrowAA,

    // AserPTA: High-performance pointer analysis with multiple solvers
    AserPTA,

    // TPA: Flow- and context-sensitive semi-sparse pointer analysis
    TPA,

    // DDA: Demand-driven pointer analysis on SVFG
    DDA,

    // DyckAA: Dyck-CFL reachability based alias analysis
    DyckAA,

    // CFL-reachability based analyses (from LLVM)
    CFLAnders,
    CFLSteens,

    // Sea-DSA: Unification-based, flow-insensitive, context-sensitive
    SeaDsa,

    // AllocAA: Simple heuristic-based allocation tracking
    AllocAA,

    // UnderApprox: Under-approximate alias analysis
    UnderApprox,

    // CclyzerAA: Datalog-based pointer analysis (cclyzer++)
    CclyzerAA,

    // Combined: Multiple backends merged together
    Combined,

    // LLVM built-in analyses
    BasicAA,
    TBAA,
    GlobalsAA,
    SCEVAA,
    SRAA,
  };

  Implementation impl;

  /**
   * @brief Context sensitivity mode
   */
  enum class ContextSensitivity {
    None,      // Context-insensitive
    KCallSite, // k-call-site sensitive (k-CFA)
    KOrigin,   // k-origin sensitive (AserPTA only)
    Adaptive,  // Adaptive context sensitivity (TPA only)
  };

  ContextSensitivity ctxSens;

  /**
   * @brief k-limit for k-CFA analysis (0 = context-insensitive)
   *
   * For KCallSite mode: k=0 means CI, k=1 means 1-CFA, k=2 means 2-CFA, etc.
   * For TPA: k-limit controls maximum call string depth
   */
  unsigned kLimit;

  /**
   * @brief Field sensitivity (for implementations that support it)
   *
   * true: Track individual struct fields separately
   * false: Treat entire objects as single entities
   */
  bool fieldSensitive;

  /**
   * @brief Solver algorithm (for AserPTA)
   */
  enum class Solver {
    Default, // Use default solver for the implementation
    Wave,    // WavePropagation solver (AserPTA)
    Deep,    // DeepPropagation solver (AserPTA)
    Basic,   // Basic/PartialUpdate solver (AserPTA)
  };

  Solver solver;

  /**
   * @brief Default constructor: Creates SparrowAA, context-insensitive
   * configuration
   *
   * @warning This default constructor exists for convenience but explicit
   * factory methods (e.g., SparrowAA_NoCtx()) are preferred. When using this
   * default constructor, be aware that it creates a SparrowAA
   * context-insensitive analysis configuration.
   *
   * @note For explicit configuration, prefer factory methods:
   *       - SparrowAA_NoCtx() - explicit context-insensitive SparrowAA
   *       - TPA_1CFA() - explicit TPA with 1-CFA
   *       - etc.
   */
  AAConfig()
      : impl(Implementation::SparrowAA), ctxSens(ContextSensitivity::None),
        kLimit(0), fieldSensitive(true), solver(Solver::Default) {}

  // Constructor with explicit parameters
  AAConfig(Implementation i, ContextSensitivity cs, unsigned k, bool fs,
           Solver s)
      : impl(i), ctxSens(cs), kLimit(k), fieldSensitive(fs), solver(s) {}

  // Factory methods for common configurations

  // Precision-oriented presets (select a default integrated backend for each
  // flow/context-sensitivity tier):
  //   FICI: Flow-Insensitive, Context-Insensitive  -> SparrowAA (0-CFA)
  //   FICS: Flow-Insensitive, Context-Sensitive    -> SparrowAA (k-CFA)
  //   FSCI: Flow-Sensitive,   Context-Insensitive  -> TPA (0-CFA)
  //   FSCS: Flow-Sensitive,   Context-Sensitive    -> TPA (k-CFA)
  static AAConfig FICI() { return SparrowAA_NoCtx(); }

  static AAConfig FICS(unsigned k = 1) {
    if (k == 0)
      return SparrowAA_NoCtx();
    return {Implementation::SparrowAA, ContextSensitivity::KCallSite, k, true,
            Solver::Default};
  }

  static AAConfig FSCI() { return TPA_NoCtx(); }

  static AAConfig FSCS(unsigned k = 1) {
    return k == 0 ? TPA_NoCtx() : TPA_KCFA(k);
  }

  // SparrowAA variants
  static AAConfig SparrowAA_NoCtx() {
    return {Implementation::SparrowAA, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig SparrowAA_1CFA() {
    return {Implementation::SparrowAA, ContextSensitivity::KCallSite, 1, true,
            Solver::Default};
  }

  static AAConfig SparrowAA_2CFA() {
    return {Implementation::SparrowAA, ContextSensitivity::KCallSite, 2, true,
            Solver::Default};
  }

  // AserPTA variants
  static AAConfig AserPTA_NoCtx(Solver s = Solver::Wave) {
    return {Implementation::AserPTA, ContextSensitivity::None, 0, true, s};
  }

  static AAConfig AserPTA_1CFA(Solver s = Solver::Wave) {
    return {Implementation::AserPTA, ContextSensitivity::KCallSite, 1, true, s};
  }

  static AAConfig AserPTA_2CFA(Solver s = Solver::Wave) {
    return {Implementation::AserPTA, ContextSensitivity::KCallSite, 2, true, s};
  }

  static AAConfig AserPTA_Origin(Solver s = Solver::Wave) {
    return {Implementation::AserPTA, ContextSensitivity::KOrigin, 1, true, s};
  }

  // TPA variants
  static AAConfig TPA_NoCtx() {
    return {Implementation::TPA, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig TPA_1CFA() {
    return {Implementation::TPA, ContextSensitivity::KCallSite, 1, true,
            Solver::Default};
  }

  static AAConfig TPA_2CFA() {
    return {Implementation::TPA, ContextSensitivity::KCallSite, 2, true,
            Solver::Default};
  }

  static AAConfig TPA_3CFA() {
    return {Implementation::TPA, ContextSensitivity::KCallSite, 3, true,
            Solver::Default};
  }

  static AAConfig TPA_KCFA(unsigned k) {
    return {Implementation::TPA, ContextSensitivity::KCallSite, k, true,
            Solver::Default};
  }

  /// Selective: 0-CFA at direct calls, k-CFA at indirect calls.
  static AAConfig TPA_Selective(unsigned k = 1) {
    return {Implementation::TPA, ContextSensitivity::Adaptive, k, true,
            Solver::Default};
  }

  // DDA (demand-driven on SVFG)
  static AAConfig DDA_NoCtx() {
    return {Implementation::DDA, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  // Other analyses (no context sensitivity)
  static AAConfig DyckAA() {
    return {Implementation::DyckAA, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig CFLAnders() {
    return {Implementation::CFLAnders, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig CFLSteens() {
    return {Implementation::CFLSteens, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig SeaDsa_CI() {
    return {Implementation::SeaDsa, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig SeaDsa_CS() {
    return {Implementation::SeaDsa, ContextSensitivity::KCallSite, 1, true,
            Solver::Default};
  }

  static AAConfig SeaDsa() { return SeaDsa_CS(); }

  static AAConfig AllocAA() {
    return {Implementation::AllocAA, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig UnderApprox() {
    return {Implementation::UnderApprox, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig CclyzerAA_Default() {
    return {Implementation::CclyzerAA, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig CclyzerAA_1CFA() {
    return {Implementation::CclyzerAA, ContextSensitivity::KCallSite, 1, true,
            Solver::Default};
  }

  static AAConfig CclyzerAA_2CFA() {
    return {Implementation::CclyzerAA, ContextSensitivity::KCallSite, 2, true,
            Solver::Default};
  }

  static AAConfig Combined() {
    return {Implementation::Combined, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  // LLVM built-ins
  static AAConfig BasicAA() {
    return {Implementation::BasicAA, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig TBAA() {
    return {Implementation::TBAA, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig GlobalsAA() {
    return {Implementation::GlobalsAA, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig SCEVAA() {
    return {Implementation::SCEVAA, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  static AAConfig SRAA() {
    return {Implementation::SRAA, ContextSensitivity::None, 0, true,
            Solver::Default};
  }

  // Comparison operators
  bool operator==(const AAConfig &other) const {
    return impl == other.impl && ctxSens == other.ctxSens &&
           kLimit == other.kLimit && fieldSensitive == other.fieldSensitive &&
           solver == other.solver;
  }

  bool operator!=(const AAConfig &other) const { return !(*this == other); }

  // Get human-readable name
  std::string getName() const;
};

// ===== Utility Functions =====

/**
 * @brief Parse a string to AAConfig
 *
 * Parses common string representations of alias analysis configurations
 * and returns the corresponding AAConfig. Supports:
 * - Precision presets:
 *   - "fici" -> FICI() (SparrowAA_NoCtx)
 *   - "fics", "fics-1cfa", "fics-<k>[cfa]" -> FICS(k) (SparrowAA k-CFA)
 *   - "fsci" -> FSCI() (TPA_NoCtx)
 *   - "fscs", "fscs-1cfa", "fscs-<k>[cfa]" -> FSCS(k) (TPA k-CFA)
 * - "andersen", "sparrow-aa", "sparrowaa" -> SparrowAA_NoCtx
 * - "andersen-1cfa", "sparrow-aa-1cfa", "1cfa" -> SparrowAA_1CFA
 * - "andersen-2cfa", "sparrow-aa-2cfa", "2cfa" -> SparrowAA_2CFA
 * - "aser-pta", "aserpta" -> AserPTA_NoCtx
 * - "aser-pta-1cfa" -> AserPTA_1CFA
 * - "tpa", "tpa-0cfa" -> TPA_NoCtx
 * - "tpa-1cfa" -> TPA_1CFA
 * - "tpa-2cfa" -> TPA_2CFA
 * - "dyck", "dyckaa" -> DyckAA
 * - "cfl-anders", "cflanders" -> CFLAnders
 * - "cfl-steens", "cflsteens" -> CFLSteens
 * - "seadsa" -> SeaDsa
 * - "allocaa", "alloc" -> AllocAA
 * - "combined" -> Combined
 * - "underapprox" -> UnderApprox
 *
 * @param str String representation of the alias analysis
 * @param fallback Config to return if string is unknown - MUST be explicitly
 * specified. This ensures users are aware of what fallback analysis will be
 * used.
 * @return AAConfig corresponding to the string, or fallback if unknown
 *
 * @note The fallback parameter is required - there is no default. This ensures
 *       users explicitly choose what analysis to use when parsing fails.
 */
AAConfig parseAAConfigFromString(const std::string &str,
                                 const AAConfig &fallback);

} // namespace lotus
