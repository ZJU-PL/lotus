/*
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

/*
 *  Copyright Morten K. Schou
 */

/*
 * File:   JSONSerialization.h
 * Author: Morten K. Schou <morten@h-schou.dk>
 */

#ifndef PDAAAL_JSONSERIALIZATION_H
#define PDAAAL_JSONSERIALIZATION_H

#include "PDA.h"
#include "PAutomaton.h"
#include "PAutomatonProduct.h"
#include <nlohmann/json.hpp>
#include <cassert>
#include <sstream>
#include <string>

namespace pdaaal {

    namespace details {
        template<typename label_t>
        std::string label_to_string(const label_t& label) {
            if constexpr (std::is_same_v<label_t, std::string>) {
                return label;
            } else {
                std::stringstream ss;
                ss << label;
                return ss.str();
            }
        }

        template<typename label_t, typename W, fut::type Container, typename state_t, bool ssm>
        void pda_rule_to_json(nlohmann::json& j_state, nlohmann::json& j_rule, const std::string& pre_label,
                              const typename internal::PDA<W, Container>::rule_t& rule,
                              const PDA<label_t, W, Container, state_t, ssm>& pda) {
            switch (rule._operation) {
                case POP:
                    j_rule["pop"] = "";
                    break;
                case SWAP:
                    j_rule["swap"] = label_to_string(pda.get_symbol(rule._op_label));
                    break;
                case NOOP:
                    j_rule["swap"] = pre_label;
                    break;
                case PUSH:
                    j_rule["push"] = label_to_string(pda.get_symbol(rule._op_label));
                    break;
                default:
                    assert(false);
            }
            if constexpr (W::is_weight) {
                j_rule["weight"] = rule._weight;
            }
            if (j_state.contains(pre_label)) {
                if (!j_state[pre_label].is_array()) {
                    auto temp_rule = j_state[pre_label];
                    j_state[pre_label] = nlohmann::json::array();
                    j_state[pre_label].emplace_back(temp_rule);
                }
                j_state[pre_label].emplace_back(j_rule);
            } else {
                j_state[pre_label] = j_rule;
            }
        }

        template<typename label_t, typename W>
        void params_state_names(nlohmann::json& j, const PDA<label_t, W, fut::type::vector, size_t, true>&) {
            j["state-names"] = false;
        }
        template<typename label_t, typename W, typename state_t>
        void params_state_names(nlohmann::json& j, const PDA<label_t, W, fut::type::vector, state_t, false>&) {
            j["state-names"] = true;
        }
        template<typename label_t, typename state_t, bool skip_state_mapping>
        void params_weight_type(nlohmann::json& j, const PDA<label_t, weight<void>, fut::type::vector, state_t, skip_state_mapping>&) {
            j["weight-type"] = "none";
        }
        template<typename Inner, std::size_t N, typename label_t, typename state_t, bool skip_state_mapping>
        void params_weight_type(nlohmann::json& j, const PDA<label_t, weight<std::array<Inner, N>>, fut::type::vector, state_t, skip_state_mapping>&) {
            static_assert(weight<std::array<Inner, N>>::is_weight);
            j["weight-type"] = nlohmann::json::array();
            if constexpr (weight<std::array<Inner, N>>::is_signed) {
                j["weight-type"].emplace_back("int");
            } else {
                j["weight-type"].emplace_back("uint");
            }
            j["weight-type"].emplace_back(N);
        }
        template<typename Inner, typename label_t, typename state_t, bool skip_state_mapping>
        void params_weight_type(nlohmann::json& j, const PDA<label_t, weight<std::vector<Inner>>, fut::type::vector, state_t, skip_state_mapping>&) {
            static_assert(weight<std::vector<Inner>>::is_weight);
            j["weight-type"] = nlohmann::json::array();
            if constexpr (weight<std::vector<Inner>>::is_signed) {
                j["weight-type"].emplace_back("int");
            } else {
                j["weight-type"].emplace_back("uint");
            }
        }
        template<typename label_t, typename W, typename state_t, bool skip_state_mapping>
        void params_weight_type(nlohmann::json& j, const PDA<label_t, W, fut::type::vector, state_t, skip_state_mapping>&) {
            if constexpr (W::is_weight) {
                if constexpr (W::is_signed) {
                    j["weight-type"] = "int";
                } else {
                    j["weight-type"] = "uint";
                }
            }
        }
    } // namespace details

    template<typename label_t, typename W, fut::type Container>
    void to_json(nlohmann::json& j, const PDA<label_t, W, Container, size_t, true>& pda) {
        j = nlohmann::json::object();
        auto j_states = nlohmann::json::array();
        for (const auto& state : pda.states()) {
            auto j_state = nlohmann::json::object();
            for (const auto& [rule, labels] : state._rules) {
                if (labels.wildcard()) {
                    auto j_rule = nlohmann::json::object();
                    j_rule["to"] = rule._to;
                    details::pda_rule_to_json(j_state, j_rule, "*", rule, pda);
                } else {
                    for (auto label : labels.labels()) {
                        auto j_rule = nlohmann::json::object();
                        j_rule["to"] = rule._to;
                        details::pda_rule_to_json(j_state, j_rule, details::label_to_string(pda.get_symbol(label)), rule, pda);
                    }
                }
            }
            j_states.emplace_back(j_state);
        }
        j["states"] = j_states;
    }

    template<typename label_t, typename W, fut::type Container, typename state_t>
    void to_json(nlohmann::json& j, const PDA<label_t, W, Container, state_t, false>& pda) {
        j = nlohmann::json::object();
        auto j_states = nlohmann::json::object();
        size_t state_i = 0;
        for (const auto& state : pda.states()) {
            auto j_state = nlohmann::json::object();
            for (const auto& [rule, labels] : state._rules) {
                std::stringstream ss;
                ss << pda.get_state(rule._to);
                if (labels.wildcard()) {
                    auto j_rule = nlohmann::json::object();
                    j_rule["to"] = ss.str();
                    details::pda_rule_to_json(j_state, j_rule, "*", rule, pda);
                } else {
                    for (auto label : labels.labels()) {
                        auto j_rule = nlohmann::json::object();
                        j_rule["to"] = ss.str();
                        details::pda_rule_to_json(j_state, j_rule, details::label_to_string(pda.get_symbol(label)), rule, pda);
                    }
                }
            }
            std::stringstream ss;
            ss << pda.get_state(state_i);
            j_states[ss.str()] = j_state;
            ++state_i;
        }
        while (state_i < pda.state_map_size()) {
            std::stringstream ss;
            ss << pda.get_state(state_i);
            j_states[ss.str()] = nlohmann::json::object();
            ++state_i;
        }
        j["states"] = j_states;
    }

    template<bool with_initial = true, typename label_t, typename W, typename state_t, bool skip_state_mapping, TraceInfoType trace_info_type>
    void to_json_impl(nlohmann::json& j, const PAutomaton<label_t, W, state_t, skip_state_mapping, trace_info_type>& automaton) {
        j = nlohmann::json::object();
        size_t num_pda_states = automaton.pda().states().size();
        nlohmann::json j_edges = nlohmann::json::array();
        for (const auto& state : automaton.states()) {
            nlohmann::json j_from;
            if constexpr (skip_state_mapping) {
                j_from = state->_id;
            } else {
                if (auto s = automaton.get_state_optional(state->_id); s) {
                    j_from = details::label_to_string(s.value());
                } else {
                    j_from = state->_id;
                }
            }
            if constexpr (with_initial) {
                if (state->_id < num_pda_states) {
                    j["initial"].emplace_back(j_from);
                }
            }
            if (state->_accepting) {
                j["accepting"].emplace_back(j_from);
            }
            for (const auto& [to, labels] : state->_edges) {
                nlohmann::json j_to;
                if constexpr (skip_state_mapping) {
                    j_to = to;
                } else {
                    if (auto s = automaton.get_state_optional(to); s) {
                        j_to = details::label_to_string(s.value());
                    } else {
                        j_to = to;
                    }
                }
                for (const auto& [label, tw] : labels) {
                    j_edges.emplace_back(nlohmann::json::array(
                        {j_from,
                         label == automaton.epsilon ? "" : details::label_to_string(automaton.get_symbol(label)),
                         j_to}));
                }
            }
        }
        j["edges"] = j_edges;
    }

    template<typename label_t, typename W, typename state_t, bool skip_state_mapping, TraceInfoType trace_info_type>
    void to_json(nlohmann::json& j, const PAutomaton<label_t, W, state_t, skip_state_mapping, trace_info_type>& automaton) {
        to_json_impl(j, automaton);
    }

    template<typename label_t, typename W, fut::type Container, typename state_t, bool skip_state_mapping, TraceInfoType trace_info_type>
    void to_json(nlohmann::json& j,
                 const PAutomatonProduct<PDA<label_t, W, Container, state_t, skip_state_mapping>,
                                         PAutomaton<label_t, W, state_t, skip_state_mapping, trace_info_type>,
                                         W, trace_info_type>& instance) {
        j = nlohmann::json::array();
        j.emplace_back(nlohmann::json::object());
        details::params_state_names(j.back(), instance.pda());
        details::params_weight_type(j.back(), instance.pda());
        j.emplace_back(instance.pda());
        j.emplace_back();
        to_json_impl<false>(j.back(), instance.initial_automaton());
        j.emplace_back();
        to_json_impl<false>(j.back(), instance.final_automaton());
    }

    template<typename label_t, typename W, fut::type Container, typename state_t, bool skip_state_mapping>
    [[nodiscard]] nlohmann::json to_json(const PDA<label_t, W, Container, state_t, skip_state_mapping>& pda) {
        nlohmann::json j;
        j["pda"] = pda;
        return j;
    }

    template<typename label_t, typename W, typename state_t, bool skip_state_mapping, TraceInfoType trace_info_type>
    [[nodiscard]] nlohmann::json to_json(const PAutomaton<label_t, W, state_t, skip_state_mapping, trace_info_type>& automaton,
                                         const std::string& name = "P-automaton") {
        nlohmann::json j;
        j[name] = automaton;
        return j;
    }

    template<typename pda_t, typename automaton_t, typename W, TraceInfoType trace_info_type>
    [[nodiscard]] nlohmann::json to_json(const PAutomatonProduct<pda_t, automaton_t, W, trace_info_type>& instance) {
        nlohmann::json j;
        j["instance"] = instance;
        return j;
    }

} // namespace pdaaal

#endif // PDAAAL_JSONSERIALIZATION_H
