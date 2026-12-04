"""Spec-aware C11 lexical analyzer with exact source byte offsets."""

from __future__ import annotations

from dataclasses import dataclass

# Ordered longest-match first so multi-char tokens never split prematurely.
_MULTI_OPS: tuple[str, ...] = (
    "<<=",
    ">>=",
    "...",
    "==",
    "!=",
    "<=",
    ">=",
    "&&",
    "||",
    "++",
    "--",
    "->",
    "+=",
    "-=",
    "*=",
    "/=",
    "%=",
    "&=",
    "|=",
    "^=",
    "<<",
    ">>",
    "##",
)

_SINGLE_OPS: frozenset[str] = frozenset("+-*/%<>=!~&|^?:")
_PUNCT: frozenset[str] = frozenset("()[]{};,.")
_STRING_PREFIXES: tuple[str, ...] = ("u8", "u", "U", "L")


@dataclass(frozen=True)
class Token:
    kind: str  # PREPROC, COMMENT, STRING, CHAR, NUMBER, IDENT, OP, PUNCT, WHITESPACE, UNKNOWN
    text: str
    start: int
    end: int
    line: int
    col: int


def _advance_line_col(text: str, start: int, end: int, line: int, col: int) -> tuple[int, int]:
    seg = text[start:end]
    nl = seg.count("\n")
    if nl == 0:
        return line, col + (end - start)
    last_nl = seg.rfind("\n")
    return line + nl, len(seg) - last_nl


def _scan_preproc(src: str, pos: int, n: int) -> int:
    """Scan a preprocessor directive starting at '#' through logical end of line."""
    i = pos + 1
    while i < n:
        ch = src[i]
        if ch == "\\" and i + 1 < n:
            if src[i + 1] == "\n":
                i += 2
                continue
            if src[i + 1] == "\r" and i + 2 < n and src[i + 2] == "\n":
                i += 3
                continue
            i += 2
            continue
        if ch == "/" and i + 1 < n and src[i + 1] == "*":
            end_c = src.find("*/", i + 2)
            if end_c == -1:
                return n
            i = end_c + 2
            continue
        if ch == "/" and i + 1 < n and src[i + 1] == "/":
            nl = src.find("\n", i + 2)
            return n if nl == -1 else nl
        if ch == '"' or ch == "'":
            quote = ch
            i += 1
            while i < n:
                if src[i] == "\\" and i + 1 < n:
                    i += 2
                    continue
                if src[i] == quote:
                    i += 1
                    break
                if src[i] == "\n":
                    return i
                i += 1
            continue
        if ch == "\n":
            return i
        i += 1
    return n


def _scan_line_comment(src: str, pos: int, n: int) -> int:
    i = pos + 2
    while i < n:
        if src[i] == "\\" and i + 1 < n:
            if src[i + 1] == "\n":
                i += 2
                continue
            if src[i + 1] == "\r" and i + 2 < n and src[i + 2] == "\n":
                i += 3
                continue
        if src[i] == "\n":
            return i
        i += 1
    return n


def _scan_quoted(src: str, pos: int, n: int, quote: str) -> int:
    i = pos + 1
    while i < n:
        ch = src[i]
        if ch == "\\" and i + 1 < n:
            i += 2
            continue
        if ch == quote:
            return i + 1
        if ch == "\n":
            return i
        i += 1
    return n


def _scan_number(src: str, pos: int, n: int) -> int:
    i = pos
    if src[i] == ".":
        i += 1
    while i < n:
        ch = src[i]
        if ch in ("e", "E", "p", "P") and i + 1 < n and src[i + 1] in ("+", "-"):
            i += 2
            continue
        if ch.isalnum() or ch in ("_", "."):
            i += 1
            continue
        break
    return i


def tokenize_c(src: str) -> list[Token]:
    """Tokenize C11 source code while preserving exact offsets, lines, and columns."""
    tokens: list[Token] = []
    n = len(src)
    pos = 0
    line = 1
    col = 1
    at_line_start = True

    while pos < n:
        old_pos = pos
        ch = src[pos]

        # 1. Whitespace
        if ch in " \t\r\n\f\v":
            i = pos + 1
            saw_nl = ch == "\n"
            while i < n and src[i] in " \t\r\n\f\v":
                if src[i] == "\n":
                    saw_nl = True
                i += 1
            tokens.append(Token("WHITESPACE", src[pos:i], pos, i, line, col))
            line, col = _advance_line_col(src, pos, i, line, col)
            pos = i
            if saw_nl:
                at_line_start = True
            continue

        # 2. Preprocessor directive at logical start of line
        if ch == "#" and at_line_start:
            end = _scan_preproc(src, pos, n)
            tokens.append(Token("PREPROC", src[pos:end], pos, end, line, col))
            line, col = _advance_line_col(src, pos, end, line, col)
            pos = end
            at_line_start = False
            continue

        # 3. Comments
        if ch == "/" and pos + 1 < n:
            nxt = src[pos + 1]
            if nxt == "/":
                end = _scan_line_comment(src, pos, n)
                tokens.append(Token("COMMENT", src[pos:end], pos, end, line, col))
                line, col = _advance_line_col(src, pos, end, line, col)
                pos = end
                continue
            if nxt == "*":
                end_c = src.find("*/", pos + 2)
                end = n if end_c == -1 else end_c + 2
                tokens.append(Token("COMMENT", src[pos:end], pos, end, line, col))
                line, col = _advance_line_col(src, pos, end, line, col)
                pos = end
                continue

        at_line_start = False

        # 4. Prefixed string/char literals (u8"...", L'...', etc.)
        matched_prefix = False
        for pfx in _STRING_PREFIXES:
            plen = len(pfx)
            if src.startswith(pfx, pos) and pos + plen < n and src[pos + plen] in ('"', "'"):
                quote = src[pos + plen]
                end = _scan_quoted(src, pos + plen, n, quote)
                kind = "STRING" if quote == '"' else "CHAR"
                tokens.append(Token(kind, src[pos:end], pos, end, line, col))
                line, col = _advance_line_col(src, pos, end, line, col)
                pos = end
                matched_prefix = True
                break
        if matched_prefix:
            continue

        # 5. Plain string/char literals
        if ch == '"':
            end = _scan_quoted(src, pos, n, '"')
            tokens.append(Token("STRING", src[pos:end], pos, end, line, col))
            line, col = _advance_line_col(src, pos, end, line, col)
            pos = end
            continue
        if ch == "'":
            end = _scan_quoted(src, pos, n, "'")
            tokens.append(Token("CHAR", src[pos:end], pos, end, line, col))
            line, col = _advance_line_col(src, pos, end, line, col)
            pos = end
            continue

        # 6. Numeric literals (including leading dot float like .5)
        if ch.isdigit() or (ch == "." and pos + 1 < n and src[pos + 1].isdigit()):
            end = _scan_number(src, pos, n)
            tokens.append(Token("NUMBER", src[pos:end], pos, end, line, col))
            line, col = _advance_line_col(src, pos, end, line, col)
            pos = end
            continue

        # 7. Identifiers and keywords
        if ch.isalpha() or ch == "_":
            i = pos + 1
            while i < n and (src[i].isalnum() or src[i] == "_"):
                i += 1
            tokens.append(Token("IDENT", src[pos:i], pos, i, line, col))
            line, col = _advance_line_col(src, pos, i, line, col)
            pos = i
            continue

        # 8. Multi-char operators
        matched_op = False
        for op in _MULTI_OPS:
            if src.startswith(op, pos):
                end = pos + len(op)
                tokens.append(Token("OP", op, pos, end, line, col))
                line, col = _advance_line_col(src, pos, end, line, col)
                pos = end
                matched_op = True
                break
        if matched_op:
            continue

        # 9. Single-char operators & punctuation
        if ch in _SINGLE_OPS:
            tokens.append(Token("OP", ch, pos, pos + 1, line, col))
            col += 1
            pos += 1
            continue

        if ch in _PUNCT:
            tokens.append(Token("PUNCT", ch, pos, pos + 1, line, col))
            col += 1
            pos += 1
            continue

        # 10. Guaranteed forward progress fallback for any unexpected character
        tokens.append(Token("UNKNOWN", ch, pos, pos + 1, line, col))
        line, col = _advance_line_col(src, pos, pos + 1, line, col)
        pos += 1

        if pos <= old_pos:  # pragma: no cover - defensive invariant
            raise RuntimeError(f"Lexer failed to advance at offset {pos}")

    return tokens
