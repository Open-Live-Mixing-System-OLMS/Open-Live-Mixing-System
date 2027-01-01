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

#ifndef LSP_PLUG_IN_COMMON_ENVCONFIG_H_
#define LSP_PLUG_IN_COMMON_ENVCONFIG_H_

namespace lsp
{
    /**
     * Check that environment variable with specific value is set to logically true value
     * @param name name of environment variable
     * @return
     *   true if environment variable is set to one of case-insensitive values: '1', 'on', 'yes', 'true'
     *   false if environment variable is not set
     *   false otherwise
     */
    bool env_check_enabled(const char *name);

    /**
     * Check that environment variable with specific value is set to logically false value
     * @param name name of environment variable
     * @return
     *   true if environment variable is set to one of case-insensitive values: '0', 'off', 'no', 'false'
     *   false otherwise
     */
    bool env_check_disabled(const char *name);

} /* namespace lsp */


#endif /* LSP_PLUG_IN_COMMON_ENVCONFIG_H_ */
