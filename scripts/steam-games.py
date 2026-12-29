#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Make tools/steam-games.h from the program "proton" of ValveSoftware/Proton.

usage: steam-games.py path/to/proton > tools/steam-games.h

It has lists of games that need an option, a variable or another DLL. The program is
only parsed, never run.
"""
import ast
import sys


def strings(node):
    """the values of a list of strings, or None"""
    if isinstance(node, (ast.List, ast.Tuple)) and all(isinstance(e, ast.Constant) and isinstance(e.value, str) for e in node.elts):
        return [e.value for e in node.elts]
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return [node.value]
    return None


def is_game(node):
    """appid, os.environ.get("SteamGameId", 0), os.environ["SteamAppId"]"""
    text = ast.unparse(node)
    return text == 'appid' or 'SteamGameId' in text or 'SteamAppId' in text


def games_of(test):
    """the games that a condition is for, or None if it depends on more"""
    if isinstance(test, ast.Compare) and len(test.ops) == 1 and isinstance(test.ops[0], (ast.In, ast.Eq)) and is_game(test.left):
        return strings(test.comparators[0])
    # unless the user has set the variable, which LSW checks as well
    if isinstance(test, ast.BoolOp) and isinstance(test.op, ast.And) and len(test.values) == 2:
        first, second = test.values
        if ' not in ' in ast.unparse(first) and 'env' in ast.unparse(first):
            return games_of(second)
    return None


def actions(statement):
    if isinstance(statement, ast.Expr) and isinstance(statement.value, ast.Call):
        call = statement.value
        if ast.unparse(call.func) == 'ret.add':
            yield 'option', call.args[0].value, None
        elif ast.unparse(call.func) == 'self.env.setdefault' and isinstance(call.args[1], ast.Constant):
            yield 'variable', call.args[0].value, call.args[1].value
    elif isinstance(statement, ast.Assign) and isinstance(statement.targets[0], ast.Subscript) and isinstance(statement.value, ast.Constant):
        target = statement.targets[0]
        name = ast.unparse(target.value)
        if isinstance(target.slice, ast.Constant):
            if name.endswith('dlloverrides'):
                yield 'override', target.slice.value, statement.value.value
            elif name in ('self.env', 'g_session.env'):
                yield 'variable', target.slice.value, statement.value.value


def main():
    found = {}
    tree = ast.parse(open(sys.argv[1]).read())
    for node in ast.walk(tree):
        for statement in node.body if isinstance(node, ast.If) and games_of(node.test) else []:
            games = games_of(node.test)
            for action in actions(statement):
                if action[1].startswith('MIMALLOC'):    # for ARM only
                    continue
                found.setdefault(action, []).extend(g for g in games if g.isdigit())

        # how many processors a game gets
        if isinstance(node, ast.Assign) and ast.unparse(node.targets[0]) == 'default_cpu_limit':
            for game, value in zip(node.value.keys, node.value.values):
                found.setdefault(('variable', 'WINE_CPU_TOPOLOGY', value.value), []).append(game.value)

    print('''/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Games that need special treatment, made by scripts/steam-games.py from the
 * program "proton" of Proton, whose copyright and licence are:
 *
 * Copyright (c) 2018-2022, Valve Corporation
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without modification,
 * are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this
 * list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 * this list of conditions and the following disclaimer in the documentation and/or
 * other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its contributors
 * may be used to endorse or promote products derived from this software without
 * specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR
 * ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
 * ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
static const struct steam_games {
\tconst char *option;
\tconst char *variable, *value;
\tconst char *override;
\tconst char *games;
} steam_games[] = {''')
    for (kind, name, value), games in found.items():
        if kind == 'option':
            first = '.option = "%s"' % name
        elif kind == 'variable':
            first = '.variable = "%s", .value = "%s"' % (name, value)
        else:
            first = '.override = "%s=%s"' % (name, value)
        lines, line = [], ''
        for game in sorted(set(games), key=int):
            if len(line) + len(game) > 80:
                lines.append(line)
                line = ''
            line += game + ' '
        lines.append(line.rstrip())
        print('\t{ %s, .games =\n%s },' % (first, '\n'.join('\t\t"%s"' % l for l in lines)))
    print('};')


main()
