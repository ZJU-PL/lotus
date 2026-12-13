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
 * File:   SAXHandlerHelpers.cpp
 * Author: Morten K. Schou <morten@h-schou.dk>
 */

#include <pdaaal/utils/SAXHandlerHelpers.h>

namespace pdaaal::parsing {

    bool SAXHandlerBase::parse_error(std::size_t location, const std::string& last_token, const nlohmann::detail::exception& e) {
        errors() << "error at line " << location << " with last token " << last_token << ". " << std::endl;
        errors() << "\terror message: " << e.what() << std::endl;
        return false;
    }

    std::ostream& SAXHandlerBase::errors() {
        _errored = true;
        return _errors;
    }

} // namespace pdaaal::parsing
