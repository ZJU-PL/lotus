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
 * File:   AutomatonPath.h
 * Author: Morten K. Schou <morten@h-schou.dk>
 *
 * Created on 24-08-2021.
 */

#ifndef PDAAAL_AUTOMATONPATH_H
#define PDAAAL_AUTOMATONPATH_H

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <tuple>
#include <utility>
#include <vector>

namespace pdaaal {

    template <bool state_pair = false>
    class AutomatonPath {
        using state_t = std::conditional_t<state_pair, std::pair<std::size_t, std::size_t>, std::size_t>;

        state_t _end{};
        std::vector<std::pair<uint32_t, state_t>> _edges{};

    public:
        AutomatonPath();
        explicit AutomatonPath(state_t end);
        AutomatonPath(const std::vector<state_t>& path, const std::vector<uint32_t>& stack);

        [[nodiscard]] bool is_null() const;
        [[nodiscard]] bool empty() const { return _edges.empty(); }
        [[nodiscard]] std::size_t edges_size() const { return _edges.size(); }
        [[nodiscard]] state_t front_state() const;
        [[nodiscard]] std::tuple<state_t, uint32_t, state_t> front_edge() const;
        void pop();
        void emplace(state_t from, uint32_t label);
        [[nodiscard]] std::vector<uint32_t> stack() const;
        [[nodiscard]] std::pair<std::vector<state_t>, std::vector<uint32_t>> get_path_and_stack() const;
        [[nodiscard]] std::pair<AutomatonPath<false>, AutomatonPath<false>> split() const;
        void remove_epsilon();

        friend bool operator==(const AutomatonPath& l, const AutomatonPath& r) {
            return l._end == r._end && l._edges == r._edges;
        }
        friend bool operator!=(const AutomatonPath& l, const AutomatonPath& r) { return !(l == r); }

        template <typename H>
        friend H AbslHashValue(H h, const AutomatonPath& p) {
            return H::combine(std::move(h), p._end, p._edges);
        }
    };

    AutomatonPath(std::size_t end) -> AutomatonPath<false>;
    AutomatonPath(std::pair<std::size_t, std::size_t> end) -> AutomatonPath<true>;
    AutomatonPath(const std::vector<std::size_t>& path, const std::vector<uint32_t>& stack) -> AutomatonPath<false>;
    AutomatonPath(const std::vector<std::pair<std::size_t, std::size_t>>& path, const std::vector<uint32_t>& stack) -> AutomatonPath<true>;

    extern template class AutomatonPath<false>;
    extern template class AutomatonPath<true>;

} // namespace pdaaal

#endif // PDAAAL_AUTOMATONPATH_H
