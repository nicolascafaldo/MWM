"""C11 syntactic context helpers for disambiguating unary vs binary operators."""

from __future__ import annotations

from .c_lexer import Token

C_KEYWORDS: frozenset[str] = frozenset(
    {
        "auto", "break", "case", "char", "const", "continue", "default", "do",
        "double", "else", "enum", "extern", "float", "for", "goto", "if",
        "inline", "int", "long", "register", "restrict", "return", "short",
        "signed", "sizeof", "static", "struct", "switch", "typedef", "union",
        "unsigned", "void", "volatile", "while", "_Alignas", "_Alignof",
        "_Atomic", "_Bool", "_Complex", "_Generic", "_Imaginary", "_Noreturn",
        "_Static_assert", "_Thread_local", "bool", "static_assert",
    }
)

TYPE_KEYWORDS: frozenset[str] = frozenset(
    {
        "void", "char", "short", "int", "long", "float", "double", "signed",
        "unsigned", "const", "volatile", "restrict", "struct", "union", "enum",
        "bool", "_Bool", "FILE", "DIR",
    }
)

CTRL_HEADER_KEYWORDS: frozenset[str] = frozenset({"if", "while", "for", "switch"})
SKIP_CALL_PARENS: frozenset[str] = frozenset(
    {"sizeof", "_Alignof", "_Static_assert", "static_assert"}
)
DECL_STARTERS: frozenset[str] = frozenset(
    {"static", "const", "volatile", "extern", "register", "restrict", "else", "do"}
)
DECL_START_PUNCT: frozenset[str] = frozenset({";", "{", "}", "(", ","})


def looks_like_type_ident(name: str) -> bool:
    if name in TYPE_KEYWORDS or name.endswith("_t"):
        return True
    return len(name) >= 2 and name[0].isupper() and any(c.islower() for c in name[1:])


def find_matching_open_paren(sig: list[Token], close_idx: int) -> int:
    depth = 0
    for j in range(close_idx, -1, -1):
        t = sig[j]
        if t.kind == "PUNCT" and t.text == ")":
            depth += 1
        elif t.kind == "PUNCT" and t.text == "(":
            depth -= 1
            if depth == 0:
                return j
    return -1


def is_paren_ctrl_or_cast(sig: list[Token], close_idx: int) -> bool:
    """Return True if `)` at close_idx ends `if/while/for/switch(...)` or a C type cast."""
    open_idx = find_matching_open_paren(sig, close_idx)
    if open_idx < 0:
        return False

    if open_idx > 0:
        before = sig[open_idx - 1]
        if before.kind == "IDENT" and before.text in CTRL_HEADER_KEYWORDS:
            return True

    inner = sig[open_idx + 1 : close_idx]
    if not inner:
        return False
    saw_type = False
    for k, it in enumerate(inner):
        if it.kind == "OP" and it.text == "*":
            continue
        if it.kind == "IDENT":
            if looks_like_type_ident(it.text):
                saw_type = True
                continue
            if k > 0 and inner[k - 1].kind == "IDENT" and inner[k - 1].text in ("struct", "union", "enum"):
                saw_type = True
                continue
        return False
    return saw_type


def is_value_ending_token(sig: list[Token], idx: int) -> bool:
    if idx < 0:
        return False
    tok = sig[idx]
    if tok.kind in ("NUMBER", "CHAR"):
        return True
    if tok.kind == "PUNCT" and tok.text == "]":
        return True
    if tok.kind == "PUNCT" and tok.text == ")":
        return not is_paren_ctrl_or_cast(sig, idx)
    if tok.kind == "OP" and tok.text in ("++", "--"):
        return True
    return tok.kind == "IDENT" and tok.text not in C_KEYWORDS


def is_binary_mul(sig: list[Token], idx: int) -> bool:
    if idx <= 0 or idx + 1 >= len(sig):
        return False
    prev, nxt = sig[idx - 1], sig[idx + 1]
    prev2 = sig[idx - 2] if idx >= 2 else None

    if prev.kind == "IDENT":
        if looks_like_type_ident(prev.text):
            return False
        if prev2 is not None and prev2.kind == "IDENT" and prev2.text in ("struct", "union", "enum"):
            return False
        if nxt.kind == "IDENT" and prev2 is not None:
            if (prev2.kind == "PUNCT" and prev2.text in DECL_START_PUNCT) or (
                prev2.kind == "IDENT" and prev2.text in DECL_STARTERS
            ) or (prev2.kind == "OP" and prev2.text == ":"):
                return False

    if not is_value_ending_token(sig, idx - 1):
        return False
    if nxt.kind == "PUNCT" and nxt.text in (")", ",", ";", "]"):
        return False
    if nxt.kind == "OP" and nxt.text in ("*", "="):
        return False
    if nxt.kind == "IDENT" and nxt.text in ("const", "volatile", "restrict"):
        return False
    return True


def is_binary_add_sub(sig: list[Token], idx: int) -> bool:
    if idx <= 0 or idx + 1 >= len(sig):
        return False
    if sig[idx - 1].kind == "STRING" or sig[idx + 1].kind == "STRING":
        return False
    return is_value_ending_token(sig, idx - 1)


def is_binary_bitand(sig: list[Token], idx: int) -> bool:
    if idx <= 0 or idx + 1 >= len(sig):
        return False
    return is_value_ending_token(sig, idx - 1)
