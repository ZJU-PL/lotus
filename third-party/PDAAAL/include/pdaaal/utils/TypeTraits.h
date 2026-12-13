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
 * File:   TypeTraits.h
 * Author: Morten K. Schou <morten@h-schou.dk>
 *
 * Created on 25-02-2021.
 */

#ifndef PDAAAL_UTILS_TYPE_TRAITS_H
#define PDAAAL_UTILS_TYPE_TRAITS_H

#include <type_traits>

namespace pdaaal::utils {

    template<class T>
    struct remove_cvref {
        using type = std::remove_cv_t<std::remove_reference_t<T>>;
    };

    template<class T>
    using remove_cvref_t = typename remove_cvref<T>::type;

} // namespace pdaaal::utils

#endif // PDAAAL_UTILS_TYPE_TRAITS_H
