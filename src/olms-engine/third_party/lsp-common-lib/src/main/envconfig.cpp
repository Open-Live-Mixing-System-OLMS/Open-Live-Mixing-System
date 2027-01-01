/*
 * Copyright (C) 2026 Linux Studio Plugins Project <https://lsp-plug.in/>
 *           (C) 2026 Vladimir Sadovnikov <sadko4u@gmail.com>
 *
 * This file is part of lsp-common-lib
 * Created on: 13 дек. 2026 г.
 *
 * lsp-common-lib is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * any later version.
 *
 * lsp-common-lib is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with lsp-common-lib. If not, see <https://www.gnu.org/licenses/>.
 */

#include <lsp-plug.in/common/envconfig.h>
#include <lsp-plug.in/stdlib/stdlib.h>

namespace lsp
{

    static bool check_true(const char *v)
    {
        switch (v[0])
        {
            case '1': // '1'
                return (v[1] == '\0');

            case 'y': // 'yes'
            case 'Y':
                return ((v[1] == 'e') || (v[1] == 'E')) &&
                       ((v[2] == 's') || (v[2] == 'S')) &&
                       (v[3] == '\0');

            case 'o': // 'on'
            case 'O':
                return ((v[1] == 'n') || (v[1] == 'N')) &&
                       (v[2] == '\0');

            case 't': // 'true'
            case 'T':
                return ((v[1] == 'r') || (v[1] == 'R')) &&
                       ((v[2] == 'u') || (v[2] == 'U')) &&
                       ((v[3] == 'e') || (v[2] == 'E')) &&
                       (v[4] == '\0');
            default:
                break;
        }
        return false;
    }

    static bool check_false(const char *v)
    {
        switch (v[0])
        {
            case '0': // '0'
                return (v[1] == '\0');

            case 'n': // 'no'
            case 'N':
                return ((v[1] == 'o') || (v[1] == 'O')) &&
                       (v[2] == '\0');

            case 'o': // 'off'
            case 'O':
                return ((v[1] == 'f') || (v[1] == 'F')) &&
                       ((v[2] == 'f') || (v[2] == 'F')) &&
                       (v[3] == '\0');

            case 'f': // 'false'
            case 'F':
                return ((v[1] == 'a') || (v[1] == 'A')) &&
                       ((v[2] == 'l') || (v[2] == 'L')) &&
                       ((v[3] == 's') || (v[2] == 'S')) &&
                       ((v[4] == 'e') || (v[2] == 'E')) &&
                       (v[5] == '\0');
            default:
                break;
        }
        return false;
    }

    bool env_check_enabled(const char *name)
    {
        const char * const value = getenv(name);
        return (value != NULL) ? check_true(value) : false;
    }

    bool env_check_disabled(const char *name)
    {
        const char * const value = getenv(name);
        return (value != NULL) ? check_false(value) : false;
    }

} /* namespace lsp */
