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
 * File:   AutomatonPath.cpp
 * Author: Morten K. Schou <morten@h-schou.dk>
 */

#include <pdaaal/AutomatonPath.h>

namespace pdaaal {

    template <bool state_pair>
    AutomatonPath<state_pair>::AutomatonPath() {
        if constexpr (state_pair) {
            _end = std::make_pair(std::numeric_limits<std::size_t>::max(), std::numeric_limits<std::size_t>::max());
        } else {
            _end = std::numeric_limits<std::size_t>::max();
        }
    }

    template <bool state_pair>
    AutomatonPath<state_pair>::AutomatonPath(state_t end) : _end(end) {
        if constexpr (state_pair) {
            assert(_end.first != std::numeric_limits<std::size_t>::max());
            assert(_end.second != std::numeric_limits<std::size_t>::max());
        } else {
            assert(_end != std::numeric_limits<std::size_t>::max());
        }
    }

    template <bool state_pair>
    AutomatonPath<state_pair>::AutomatonPath(const std::vector<state_t>& path, const std::vector<uint32_t>& stack)
        : _end(path.back()) {
        assert(path.size() == stack.size() + 1);
        _edges.reserve(stack.size());
        auto path_it = path.crbegin() + 1;
        for (auto stack_it = stack.crbegin(); stack_it != stack.crend(); ++stack_it, ++path_it) {
            _edges.emplace_back(*stack_it, *path_it);
        }
    }

    template <bool state_pair>
    bool AutomatonPath<state_pair>::is_null() const {
        if constexpr (state_pair) {
            return _end.first == std::numeric_limits<std::size_t>::max() &&
                   _end.second == std::numeric_limits<std::size_t>::max();
        } else {
            return _end == std::numeric_limits<std::size_t>::max();
        }
    }

    template <bool state_pair>
    typename AutomatonPath<state_pair>::state_t AutomatonPath<state_pair>::front_state() const {
        return _edges.empty() ? _end : _edges.back().second;
    }

    template <bool state_pair>
    std::tuple<typename AutomatonPath<state_pair>::state_t, uint32_t, typename AutomatonPath<state_pair>::state_t>
    AutomatonPath<state_pair>::front_edge() const {
        assert(!_edges.empty());
        return {_edges.back().second, _edges.back().first, _edges.size() > 1 ? _edges[_edges.size() - 2].second : _end};
    }

    template <bool state_pair>
    void AutomatonPath<state_pair>::pop() {
        assert(!_edges.empty());
        _edges.pop_back();
    }

    template <bool state_pair>
    void AutomatonPath<state_pair>::emplace(state_t from, uint32_t label) {
        assert(!is_null());
        _edges.emplace_back(label, from);
    }

    template <bool state_pair>
    std::vector<uint32_t> AutomatonPath<state_pair>::stack() const {
        std::vector<uint32_t> stack;
        stack.reserve(_edges.size());
        for (auto it = _edges.crbegin(); it != _edges.crend(); ++it) {
            stack.emplace_back(it->first);
        }
        return stack;
    }

    template <bool state_pair>
    std::pair<std::vector<typename AutomatonPath<state_pair>::state_t>, std::vector<uint32_t>>
    AutomatonPath<state_pair>::get_path_and_stack() const {
        std::pair<std::vector<state_t>, std::vector<uint32_t>> result;
        auto& [path, stack] = result;
        path.reserve(_edges.size() + 1);
        stack.reserve(_edges.size());
        for (auto it = _edges.crbegin(); it != _edges.crend(); ++it) {
            if (it->first != std::numeric_limits<uint32_t>::max()) {
                path.push_back(it->second);
                stack.push_back(it->first);
            }
        }
        path.push_back(_end);
        return result;
    }

    template <bool state_pair>
    std::pair<AutomatonPath<false>, AutomatonPath<false>> AutomatonPath<state_pair>::split() const {
        if constexpr (state_pair) {
            auto result = std::make_pair(AutomatonPath<false>(_end.first), AutomatonPath<false>(_end.second));
            auto& [first_path, second_path] = result;
            for (const auto& [label, state] : _edges) {
                first_path.emplace(state.first, label);
                second_path.emplace(state.second, label);
            }
            return result;
        } else {
            assert(false); // split should only be used for AutomatonPath with state_pair==true
            return std::make_pair(*this, *this);
        }
    }

    template <bool state_pair>
    void AutomatonPath<state_pair>::remove_epsilon() {
        if (!empty() && std::get<1>(front_edge()) == std::numeric_limits<uint32_t>::max()) {
            assert(std::get<0>(front_edge()) == std::get<2>(front_edge()));
            pop();
        }
    }

    template class AutomatonPath<false>;
    template class AutomatonPath<true>;

} // namespace pdaaal
