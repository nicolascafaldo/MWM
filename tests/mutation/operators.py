"""Context-aware C11 mutation operator engine with #ifdef awareness."""

from __future__ import annotations

import re
from dataclasses import dataclass
from typing import Iterable

from .c_lexer import Token, tokenize_c
from .c_syntax import (
    SKIP_CALL_PARENS,
    is_binary_add_sub,
    is_binary_bitand,
    is_binary_mul,
    is_value_ending_token,
)

_PREPROC_IF_RE = re.compile(r"^#\s*(if|ifdef|ifndef)\b")
_PREPROC_ENDIF_RE = re.compile(r"^#\s*endif\b")

_ROR_MAP: dict[str, tuple[str, ...]] = {
    "<": ("<=", ">="),
    "<=": ("<", ">"),
    ">": (">=", "<="),
    ">=": (">", "<"),
    "==": ("!=",),
    "!=": ("==",),
}
_LCR_MAP: dict[str, tuple[str, ...]] = {"&&": ("||",), "||": ("&&",)}
_AOR_MAP: dict[str, tuple[str, ...]] = {"+": ("-",), "-": ("+",), "*": ("/",), "/": ("*",), "%": ("/",)}
_BOR_MAP: dict[str, tuple[str, ...]] = {"&": ("|",), "|": ("&",), "^": ("&",), "<<": (">>",), ">>": ("<<",)}
_BOOL_MAP: dict[str, str] = {"true": "false", "false": "true"}


@dataclass(frozen=True)
class Mutant:
    mutant_id: str
    rel_path: str
    operator: str
    start: int
    end: int
    line: int
    col: int
    original: str
    replacement: str
    line_text: str

    def apply(self, source: str) -> str:
        return source[: self.start] + self.replacement + source[self.end :]


def _extract_line_text(source: str, start: int) -> str:
    ls = source.rfind("\n", 0, start)
    ls = 0 if ls == -1 else ls + 1
    le = source.find("\n", start)
    return source[ls : len(source) if le == -1 else le].strip()


def generate_mutants(
    rel_path: str,
    source: str,
    enabled_operators: Iterable[str] | None = None,
    *,
    active_lines: set[int] | None = None,
) -> list[Mutant]:
    """Generate deduplicated, context-filtered C11 mutants for a single source file."""
    ops = (
        set(enabled_operators)
        if enabled_operators is not None
        else {"ROR", "LCR", "AOR", "BOR", "BOOL", "NEG", "RET"}
    )
    raw_tokens = tokenize_c(source)

    sig: list[Token] = []
    sig_ifdef_depth: list[int] = []
    ifdef_depth = 0
    for t in raw_tokens:
        if t.kind == "PREPROC":
            if _PREPROC_IF_RE.match(t.text):
                ifdef_depth += 1
            elif _PREPROC_ENDIF_RE.match(t.text):
                ifdef_depth = max(0, ifdef_depth - 1)
            continue
        if t.kind in ("WHITESPACE", "COMMENT"):
            continue
        sig.append(t)
        sig_ifdef_depth.append(ifdef_depth)

    mutants: list[Mutant] = []
    seen: set[tuple[int, int, str]] = set()
    stem = rel_path.rsplit("/", 1)[-1].removesuffix(".c")

    def add_mutant(op_name: str, start: int, end: int, line: int, col: int, repl: str, tok_idx: int) -> None:
        if op_name not in ops:
            return
        if active_lines is not None and sig_ifdef_depth[tok_idx] > 0 and line not in active_lines:
            return
        orig = source[start:end]
        if orig == repl:
            return
        key = (start, end, repl)
        if key in seen:
            return
        seen.add(key)
        mid = f"{stem}:{len(mutants) + 1:04d}:{op_name}"
        mutants.append(
            Mutant(
                mutant_id=mid,
                rel_path=rel_path,
                operator=op_name,
                start=start,
                end=end,
                line=line,
                col=col,
                original=orig,
                replacement=repl,
                line_text=_extract_line_text(source, start),
            )
        )

    brace_fn_stack: list[bool] = []
    skip_paren_depth = 0
    in_case_label = False
    case_ternary_depth = 0

    n_sig = len(sig)
    for i, tok in enumerate(sig):
        prev = sig[i - 1] if i > 0 else None
        nxt = sig[i + 1] if i + 1 < n_sig else None

        if tok.kind == "PUNCT" and tok.text == "{":
            if not brace_fn_stack:
                brace_fn_stack.append(prev is not None and prev.kind == "PUNCT" and prev.text == ")")
            else:
                parent_in_fn = brace_fn_stack[-1]
                is_type_block = (
                    (prev is not None and prev.kind == "IDENT" and prev.text in ("struct", "union", "enum"))
                    or (
                        prev is not None
                        and prev.kind == "IDENT"
                        and i >= 2
                        and sig[i - 2].kind == "IDENT"
                        and sig[i - 2].text in ("struct", "union", "enum")
                    )
                )
                brace_fn_stack.append(parent_in_fn and not is_type_block)
            continue

        if tok.kind == "PUNCT" and tok.text == "}":
            if brace_fn_stack:
                brace_fn_stack.pop()
            in_case_label = False
            case_ternary_depth = 0
            continue

        if not (brace_fn_stack and brace_fn_stack[-1]):
            continue

        if skip_paren_depth > 0:
            if tok.kind == "PUNCT" and tok.text == "(":
                skip_paren_depth += 1
            elif tok.kind == "PUNCT" and tok.text == ")":
                skip_paren_depth -= 1
            continue

        if (
            tok.kind == "PUNCT"
            and tok.text == "("
            and prev is not None
            and prev.kind == "IDENT"
            and prev.text in SKIP_CALL_PARENS
        ):
            skip_paren_depth = 1
            continue

        if tok.kind == "IDENT" and tok.text == "case":
            in_case_label = True
            case_ternary_depth = 0
            continue
        if in_case_label:
            if tok.kind == "OP" and tok.text == "?":
                case_ternary_depth += 1
            elif tok.kind == "OP" and tok.text == ":":
                if case_ternary_depth > 0:
                    case_ternary_depth -= 1
                else:
                    in_case_label = False
            elif tok.kind == "PUNCT" and tok.text == ";":
                in_case_label = False
            continue

        if tok.kind == "OP" and tok.text in _ROR_MAP:
            for repl in _ROR_MAP[tok.text]:
                add_mutant("ROR", tok.start, tok.end, tok.line, tok.col, repl, i)
        elif tok.kind == "OP" and tok.text in _LCR_MAP:
            for repl in _LCR_MAP[tok.text]:
                add_mutant("LCR", tok.start, tok.end, tok.line, tok.col, repl, i)
        elif tok.kind == "OP" and tok.text in _AOR_MAP:
            ok = (
                is_binary_add_sub(sig, i)
                if tok.text in ("+", "-")
                else (is_binary_mul(sig, i) if tok.text == "*" else is_value_ending_token(sig, i - 1))
            )
            if ok:
                for repl in _AOR_MAP[tok.text]:
                    add_mutant("AOR", tok.start, tok.end, tok.line, tok.col, repl, i)
        elif tok.kind == "OP" and tok.text in _BOR_MAP:
            ok = is_binary_bitand(sig, i) if tok.text == "&" else is_value_ending_token(sig, i - 1)
            if ok:
                for repl in _BOR_MAP[tok.text]:
                    add_mutant("BOR", tok.start, tok.end, tok.line, tok.col, repl, i)
        elif tok.kind == "IDENT" and tok.text in _BOOL_MAP:
            add_mutant("BOOL", tok.start, tok.end, tok.line, tok.col, _BOOL_MAP[tok.text], i)
        elif tok.kind == "OP" and tok.text == "!":
            is_double_neg = (prev is not None and prev.kind == "OP" and prev.text == "!") or (
                nxt is not None and nxt.kind == "OP" and nxt.text == "!"
            )
            if not is_double_neg:
                add_mutant("NEG", tok.start, tok.end, tok.line, tok.col, " ", i)
        elif tok.kind == "IDENT" and tok.text == "return":
            t1 = sig[i + 1] if i + 1 < n_sig else None
            t2 = sig[i + 2] if i + 2 < n_sig else None
            t3 = sig[i + 3] if i + 3 < n_sig else None
            if t1 and t2 and t1.kind == "NUMBER" and t2.kind == "PUNCT" and t2.text == ";":
                if t1.text == "0":
                    add_mutant("RET", t1.start, t1.end, t1.line, t1.col, "1", i)
                elif t1.text == "1":
                    add_mutant("RET", t1.start, t1.end, t1.line, t1.col, "0", i)
            elif (
                t1 and t2 and t3
                and t1.kind == "OP" and t1.text == "-"
                and t2.kind == "NUMBER" and t2.text == "1"
                and t3.kind == "PUNCT" and t3.text == ";"
            ):
                add_mutant("RET", t1.start, t2.end, t1.line, t1.col, "0", i)

    return mutants
