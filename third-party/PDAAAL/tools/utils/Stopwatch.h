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

// originates from the verifypn-project.

#ifndef PDAAAL_TOOLS_UTILS_STOPWATCH_H
#define PDAAAL_TOOLS_UTILS_STOPWATCH_H

#include <chrono>

#include <ctime>

#include <sstream>


class stopwatch {
    using clock = std::chrono::high_resolution_clock;
    bool _running = false;

    clock::time_point _start;
    clock::time_point _stop;

public:
    [[nodiscard]] auto started() const { return _start; }
    [[nodiscard]] auto stopped() const { return _stop; }
    [[nodiscard]] bool running() const { return _running; }
    explicit stopwatch(bool r = true) : _running(r), _start(clock::now()), _stop(clock::now()){}
    void start() {
        if(!_running)
        {
            _running = true;
            _start = clock::now() - (_stop - _start);
        }
    }
    void stop() {
        if(_running)
        {
            _stop = clock::now();
            _running = false;
        }
    }

    [[nodiscard]] double duration() const { return std::chrono::duration_cast<std::chrono::duration<double>>(_stop-_start).count(); }

    std::ostream &operator<<(std::ostream &os) const {
        os << duration() << " s";
        return os;
    }
};

#endif // PDAAAL_TOOLS_UTILS_STOPWATCH_H
