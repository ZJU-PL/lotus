if(TARGET lotus-dfa-apa)
  set(APA_ORDER_CLI_INPUT
    "${PROJECT_SOURCE_DIR}/tests/regress/Dataflow/APA/order-policies.ll")
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(APA_EXPLICIT_ORDER_CLI_INPUT
    "${PROJECT_SOURCE_DIR}/tests/regress/Dataflow/APA/explicit-order.ll")
  set(APA_INTERPRETER_MODE_CHECKER
    "${CMAKE_CURRENT_SOURCE_DIR}/check_interpreter_mode.py")
  function(add_apa_interpreter_test name mode expected)
    add_test(NAME "${name}" COMMAND "${Python3_EXECUTABLE}"
      "${APA_INTERPRETER_MODE_CHECKER}" "${mode}" "${expected}" --
      $<TARGET_FILE:lotus-dfa-apa> "${APA_ORDER_CLI_INPUT}" ${ARGN})
    set_tests_properties("${name}" PROPERTIES
      LABELS "lotus;integration;dataflow;apa-cli" TIMEOUT 60)
  endfunction()
  add_apa_interpreter_test(apa_cli.reachable.memoize_interpretation success
    "  [interp] mode=generic memoize=true memo-budget=8192"
    --analysis=reachable --memoize-interpretation
    --interpretation-memo-budget=8192 --stdout)
  add_apa_interpreter_test(apa_cli.reaching_defs.memoize_interpretation success
    "  [interp] mode=generic memoize=true memo-budget=8192"
    --analysis=reaching_defs --memoize-interpretation
    --interpretation-memo-budget=8192 --stdout)
  add_test(NAME apa_cli.reaching_defs.fast_construction
    COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/check_fast_rd_construction.py"
    $<TARGET_FILE:lotus-dfa-apa> "${APA_ORDER_CLI_INPUT}")
  set_tests_properties(apa_cli.reaching_defs.fast_construction PROPERTIES
    LABELS "lotus;integration;dataflow;apa-cli" TIMEOUT 60)
  add_test(NAME apa_cli.inter_nonnull.prefix_evaluation
    COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/check_nonnull_context_prefix.py"
    $<TARGET_FILE:lotus-dfa-apa> "${CMAKE_CURRENT_SOURCE_DIR}/nonnull-context-prefix.ll")
  set_tests_properties(apa_cli.inter_nonnull.prefix_evaluation PROPERTIES
    LABELS "lotus;integration;dataflow;apa-cli" TIMEOUT 60)
  add_apa_interpreter_test(
    apa_cli.reaching_defs.scc_prefix_requires_fast_construction rejection
    "error: --order-scc-prefix-construction requires --order-fast-construction"
    --analysis=reaching_defs --ordering=hybrid-no-star
    --order-scc-prefix-construction --stdout)
  add_apa_interpreter_test(apa_cli.reachable.fast_construction_rejected rejection
    "error: --order-fast-construction requires generic state reaching_defs with hybrid-no-star"
    --analysis=reachable --ordering=hybrid-no-star --order-fast-construction
    --stdout)
  add_apa_interpreter_test(apa_cli.reaching_defs.fast_construction_wrong_order
    rejection
    "error: --order-fast-construction requires generic state reaching_defs with hybrid-no-star"
    --analysis=reaching_defs --ordering=hybrid --order-fast-construction --stdout)
  add_apa_interpreter_test(
    apa_cli.reachable.memoize_interpretation_default_budget success
    "  [interp] mode=generic memoize=true memo-budget=4096"
    --analysis=reachable --memoize-interpretation --stdout)
  add_apa_interpreter_test(
    apa_cli.reachable.memoize_interpretation_false success
    "  [interp] mode=generic" --analysis=reachable
    --memoize-interpretation=false --stdout)
  add_apa_interpreter_test(apa_cli.generic.memo_zero_budget_rejected rejection
    "error: --interpretation-memo-budget must be greater than zero when memoization is enabled"
    --analysis=reachable --interp=generic --memoize-interpretation
    --interpretation-memo-budget=0 --stdout)
  add_apa_interpreter_test(apa_cli.translapa.memo_flag_rejected rejection
    "error: generic memo options cannot be used with --interp=translapa"
    --analysis=reachable --interp=translapa --memoize-interpretation=false
    --stdout)
  add_apa_interpreter_test(apa_cli.translapa.memo_budget_rejected rejection
    "error: generic memo options cannot be used with --interp=translapa"
    --analysis=reachable --interp=translapa
    --interpretation-memo-budget=8192 --stdout)
  add_apa_interpreter_test(apa_cli.generic.memo_budget_without_memo_rejected
    rejection "error: --interpretation-memo-budget requires --memoize-interpretation"
    --analysis=reachable --interp=generic
    --interpretation-memo-budget=8192 --stdout)
  add_apa_interpreter_test(apa_cli.unknown_interp_rejected rejection
    "error: unknown interpreter: invalid" --analysis=reachable
    --interp=invalid --stdout)
  add_apa_interpreter_test(apa_cli.reachable.memo_interp_rejected rejection
    "error: --memo-interp is only supported for --analysis=affine"
    --analysis=reachable --memo-interp --stdout)
  add_apa_interpreter_test(
    apa_cli.affine.memo_interpreters_mutually_exclusive_rejected rejection
    "error: --memo-interp and --memoize-interpretation are mutually exclusive"
    --analysis=affine --memo-interp --memoize-interpretation --stdout)
  add_test(NAME apa_cli.explicit.valid COMMAND $<TARGET_FILE:lotus-dfa-apa>
    "${APA_EXPLICIT_ORDER_CLI_INPUT}" --analysis=reachable
    --ordering=explicit --order-sparse --order-explicit=0
    --profile-only --stdout)
  set_tests_properties(apa_cli.explicit.valid PROPERTIES
    LABELS "lotus;integration;dataflow;apa-cli" TIMEOUT 60)
  foreach(scope reachable inter_reachable inter_affine)
    foreach(policy structural expr-aware star-risk hybrid hybrid-no-star rpo random min-degree)
      set(test_name "apa_cli.${scope}.${policy}")
      add_test(NAME "${test_name}" COMMAND $<TARGET_FILE:lotus-dfa-apa>
        "${APA_ORDER_CLI_INPUT}" "--analysis=${scope}" "--ordering=${policy}"
        --stdout --measure-peak --order-trace)
      set_tests_properties("${test_name}" PROPERTIES
        PASS_REGULAR_EXPRESSION "\\[order-step\\]"
        LABELS "lotus;integration;dataflow;apa-cli" TIMEOUT 60)
    endforeach()
  endforeach()
  foreach(policy structural expr-aware star-risk hybrid hybrid-no-star)
    set(test_name "apa_cli.modular.${policy}")
    add_test(NAME "${test_name}" COMMAND $<TARGET_FILE:lotus-dfa-apa>
      "${APA_ORDER_CLI_INPUT}" --analysis=inter_reachable "--ordering=${policy}"
      --inter-engine=modular --stdout --measure-peak --order-trace)
    set_tests_properties("${test_name}" PROPERTIES
      PASS_REGULAR_EXPRESSION "\\[order-step\\]"
      LABELS "lotus;integration;dataflow;apa-cli" TIMEOUT 60)
  endforeach()
  foreach(error_case unknown_policy invalid_cap invalid_permutation)
    if(error_case STREQUAL "unknown_policy")
      set(error_args --ordering=unknown)
    elseif(error_case STREQUAL "invalid_cap")
      set(error_args --ordering=hybrid --order-star-cap=0)
    else()
      set(error_args --ordering=explicit --order-explicit=0,0)
    endif()
    add_test(NAME "apa_cli.${error_case}" COMMAND $<TARGET_FILE:lotus-dfa-apa>
      "${APA_ORDER_CLI_INPUT}" ${error_args} --stdout)
    set_tests_properties("apa_cli.${error_case}" PROPERTIES WILL_FAIL TRUE
      LABELS "lotus;integration;dataflow;apa-cli" TIMEOUT 60)
  endforeach()
endif()

lotus_label_regression_tests(dataflow)
