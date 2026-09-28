"""ternc: the Tern compiler (Python bootstrap).

    errors.py        CompileError
    lexer.py         source text -> tokens (indentation becomes INDENT/DEDENT)
    parser.py        tokens -> AST (N nodes)
    modules.py       imports and packages: loads every module, qualifies names
    types.py         type helpers and the builtin / standard-library tables
    checker.py       type checking and the safety rules (mutation, aliasing, moves, races)
    codegen/         AST -> C
        names.py         C naming and per-function variable scopes
        core.py          functions, statements, expressions, ownership, program assembly
        typedefs.py      array / map / struct layouts and their helpers
        uniqueness.py    static uniqueness analysis (removes copy-on-write checks)
        stdlib.py        JSON codecs, SQLite row readers, HTTP server glue
    hints.py         hints for compile errors (habits from other languages, close spellings)
    driver.py        command line: check / emit / build / run / test / fmt / get / lsp / guide
    tools.py         build cache, `tern test`, `tern get`
"""
