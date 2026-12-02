#!/usr/bin/env python3
"""Fail CI on PSRAM-stack flash writes, heavy esp_event work, and two sdkconfig options.

Reachability is the linked ELF call graph (objdump, including Xtensa l32r/callx
long calls) plus GCC -fcallgraph-info .ci files when those were emitted. A direct
call is an edge. A function pointer passed to another function is not: that is
how storage_service::Defer hands work to the internal-stack storage task.

Allowlist (one comment, in main/ or components/):

    // memory-ci-allow: psram-flash Worker nvs_commit reason
    // memory-ci-allow: event-handler OnIpEvent httpd_start reason

The sink may be an exact function name or a prefix with a trailing star (nvs_set_*).
See docs/memory-ci.md.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
from collections import defaultdict, deque
from pathlib import Path

BANNED = (
    "CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC",
    "CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP",
)
# spi_flash_cache_enabled is a status read. __assert_func calls it, so treating
# every spi_flash_* symbol as a write would fail every task. Writes, erases, and
# the read APIs (they disable the cache) are the sinks.
FLASH_SINK = re.compile(
    r"^(?:nvs_set_|nvs_commit$|nvs_erase|esp_partition_write|esp_partition_erase|"
    r"spi_flash_(?:write|erase|read)|esp_flash_(?:write|erase|read))"
)
EVENT_SINK = re.compile(
    r"^(?:httpd_start$|mdns_|esp_http_client_|esp_tls_|mbedtls_ssl_)"
)
DELETE_NAMES = {"vTaskDelete", "vTaskDeleteWithCaps"}
TASK_APIS = {
    "xTaskCreateWithCaps": "caps",
    "xTaskCreatePinnedToCoreWithCaps": "caps",
    "xTaskCreate": "internal",
    "xTaskCreatePinnedToCore": "internal",
    "xTaskCreateStatic": "static",
    "xTaskCreateStaticPinnedToCore": "static",
}
HANDLER_ARG = {
    "esp_event_handler_instance_register_with": 3,
    "esp_event_handler_register_with": 3,
    "esp_event_handler_instance_register": 2,
    "esp_event_handler_register": 2,
}
ALLOW_RE = re.compile(
    r"memory-ci-allow:\s*(psram-flash|event-handler)\s+([A-Za-z_]\w*)\s+([A-Za-z_]\w*\*?)"
)
SKIP_DIRS = {".git", "build", "managed_components", ".agents"}
NOT_ENTRIES = {"nullptr", "NULL", "false", "true"}
HEADER_RE = re.compile(r"^([0-9a-fA-F]+)\s+<(.+)>:\s*$")
INSN_RE = re.compile(
    r"^\s*([0-9a-fA-F]+):\s+(?:[0-9a-fA-F]{2,8}\s+)+([A-Za-z][\w.]*)\s*(.*)$"
)
SRC_RE = re.compile(
    r"^((?:/?[\w.+@-]+/)*[\w.+@-]+\.(?:c|cc|cpp|cxx|h|hpp)):(\d+)"
    r"(?:\s+\(discriminator \d+\))?\s*$"
)
SYM_RE = re.compile(r"([0-9a-fA-F]+)\s+<(.+)>\s*$")
L32R_RE = re.compile(r"a(\d+)\s*,\s*([0-9a-fA-F]+)\b", re.I)
CALLX_RE = re.compile(r"a(\d+)\b", re.I)
MOV_RE = re.compile(r"a(\d+)\s*,\s*a(\d+)\b", re.I)
NM_RE = re.compile(r"^([0-9a-fA-F]+)\s+([A-Za-z])\s+(.+)$")
MAP_RE = re.compile(
    r"^\s+(0x[0-9a-fA-F]+)\s+0x[0-9a-fA-F]+\s+\S*?([^/\s()]+\.(?:c|cc|cpp|cxx)\.obj)\)?"
)
SU_RE = re.compile(r"^(.*?):\d+:\d+:(.*)\t(\d+)\t(\S+)\s*$")
CI_NODE_RE = re.compile(r"node:\s*\{([^{}]*)\}", re.S)
CI_EDGE_RE = re.compile(r"edge:\s*\{([^{}]*)\}", re.S)
CI_TITLE_RE = re.compile(r'title:\s*"((?:\\.|[^"\\])*)"')
CI_LABEL_RE = re.compile(r'label:\s*"((?:\\.|[^"\\])*)"')
CI_SRC_RE = re.compile(r'sourcename:\s*"((?:\\.|[^"\\])*)"')
CI_DST_RE = re.compile(r'targetname:\s*"((?:\\.|[^"\\])*)"')
CALLS = {"call0", "call4", "call8", "call12"}
CALLX = {"callx0", "callx4", "callx8", "callx12"}
BRANCHES = {
    "beq", "bne", "bge", "blt", "bgeu", "bltu", "beqi", "bnei", "bbsi", "bbci",
    "ball", "bnall", "bany", "bnone", "beqz", "bnez", "bgez", "bltz",
}


def func_name(sig: str) -> str:
    s = sig.strip().replace("(anonymous namespace)::", "").replace("{anonymous}::", "")
    angle = paren = 0
    last_open = None
    for i, ch in enumerate(s):
        if ch == "<":
            angle += 1
        elif ch == ">":
            angle = max(0, angle - 1)
        elif ch == "(" and angle == 0:
            if paren == 0:
                last_open = i
            paren += 1
        elif ch == ")" and angle == 0 and paren:
            paren -= 1
    left = s[:last_open] if last_open is not None else s
    token = left.strip().split()[-1] if left.strip() else s
    if "::" in token:
        token = token.split("::")[-1]
    return token


def blank_noise(text: str) -> str:
    out = list(text)
    i = 0
    n = len(text)
    while i < n:
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            for k in range(i, j):
                out[k] = " "
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                if text[k] != "\n":
                    out[k] = " "
            i = j
        elif text[i] in "\"'":
            q = text[i]
            out[i] = " "
            i += 1
            while i < n:
                if text[i] == "\\":
                    if i + 1 < n:
                        out[i] = " "
                        if text[i + 1] != "\n":
                            out[i + 1] = " "
                        i += 2
                        continue
                if text[i] == "\n":
                    break
                if text[i] == q:
                    out[i] = " "
                    i += 1
                    break
                out[i] = " "
                i += 1
        else:
            i += 1
    return "".join(out)


def paren_span(text: str, open_idx: int):
    depth = 0
    for i in range(open_idx, len(text)):
        ch = text[i]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return i
    return None


def split_args(body: str):
    args = []
    depth = angle = 0
    cur = []
    for ch in body:
        if ch == "<":
            angle += 1
        elif ch == ">":
            angle = max(0, angle - 1)
        elif ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth = max(0, depth - 1)
        if ch == "," and depth == 0 and angle == 0:
            args.append("".join(cur).strip())
            cur = []
        else:
            cur.append(ch)
    tail = "".join(cur).strip()
    if tail or args:
        args.append(tail)
    return args


def clean_ident(arg: str):
    match = re.search(r"([A-Za-z_]\w*)\s*$", arg.strip().replace("&", ""))
    if not match:
        return None
    name = match.group(1)
    return None if name in NOT_ENTRIES else name


def string_lit(arg: str):
    match = re.search(r'"([^"]*)"', arg)
    return match.group(1) if match else None


def resolve_int(expr: str, text: str, depth: int = 0):
    expr = expr.strip().strip("()")
    if re.fullmatch(r"\d+", expr):
        return int(expr)
    if re.fullmatch(r"0x[0-9a-fA-F]+", expr):
        return int(expr, 16)
    if depth > 4 or not re.fullmatch(r"[A-Za-z_]\w*", expr):
        return None
    match = re.search(rf"\b{re.escape(expr)}\s*=\s*([^,;]+)", text)
    if not match:
        return None
    return resolve_int(match.group(1).strip(), text, depth + 1)


def caps_are_psram(expr: str, text: str):
    if "MALLOC_CAP_SPIRAM" in expr:
        return True
    ident = clean_ident(expr)
    if not ident:
        return False
    if re.search(rf"\b{re.escape(ident)}\b[^\n;]{{0,200}}MALLOC_CAP_SPIRAM", text):
        return True
    return "PSRAM" in ident.upper() or "SPIRAM" in ident.upper()


def param_names(param_text: str):
    names = []
    for param in split_args(param_text):
        pointer = re.search(r"\(\s*\*\s*([A-Za-z_]\w*)\s*\)", param)
        if pointer:
            names.append(pointer.group(1))
            continue
        cleaned = re.sub(r"\[[^\]]*\]", "", param).strip()
        match = re.search(r"([A-Za-z_]\w*)\s*(?:=.*)?$", cleaned)
        names.append(match.group(1) if match else None)
    return names


def lookback_function(text: str, brace_idx: int):
    j = brace_idx - 1
    while j >= 0 and text[j] in " \t\n\r":
        j -= 1
    while j >= 0:
        k = j
        while k >= 0 and (text[k].isalnum() or text[k] == "_"):
            k -= 1
        word = text[k + 1 : j + 1]
        if word in {"const", "noexcept", "override", "final", "volatile"}:
            j = k
            while j >= 0 and text[j] in " \t\n\r":
                j -= 1
            continue
        break
    if j < 0 or text[j] != ")":
        return None
    end = j
    depth = 0
    while j >= 0:
        if text[j] == ")":
            depth += 1
        elif text[j] == "(":
            depth -= 1
            if depth == 0:
                break
        j -= 1
    if j < 0 or text[j] != "(":
        return None
    params = text[j + 1 : end]
    window = text[max(0, j - 120) : j]
    match = re.search(r"([A-Za-z_~][\w:]*)\s*$", window)
    if not match:
        return None
    name = match.group(1).split("::")[-1]
    if name in {"if", "for", "while", "switch", "catch", "return"}:
        return None
    return name, param_names(params)


class Task:
    def __init__(self, kind, entry, rtos_name, file, line, stack):
        self.kind = kind
        self.entry = entry
        self.rtos_name = rtos_name or "-"
        self.file = file
        self.line = line
        self.stack = stack

    def key(self):
        return f"{self.rtos_name}\t{self.entry}\t{self.file}"


class Handler:
    def __init__(self, entry, file, line):
        self.entry = entry
        self.file = file
        self.line = line


def scan_file(original: str, relpath: str):
    blank = blank_noise(original)
    creates = []
    handlers = []
    allows = []
    for line_no, line in enumerate(original.splitlines(), 1):
        for match in ALLOW_RE.finditer(line):
            allows.append((match.group(1), match.group(2), match.group(3), relpath, line_no))
    func_stack = []
    depth = 0
    i = 0
    n = len(blank)
    apis = set(TASK_APIS) | set(HANDLER_ARG)
    while i < n:
        ch = blank[i]
        if ch == "{":
            sig = lookback_function(blank, i)
            if sig:
                func_stack.append((sig[0], sig[1], depth))
            depth += 1
            i += 1
            continue
        if ch == "}":
            depth = max(0, depth - 1)
            if func_stack and func_stack[-1][2] == depth:
                func_stack.pop()
            i += 1
            continue
        if ch == "_" or ch.isalpha():
            start = i
            i += 1
            while i < n and (blank[i].isalnum() or blank[i] == "_"):
                i += 1
            name = blank[start:i]
            if name not in apis:
                continue
            if start > 0 and (blank[start - 1].isalnum() or blank[start - 1] == "_"):
                continue
            j = i
            while j < n and blank[j] in " \t\n\r":
                j += 1
            if j >= n or blank[j] != "(":
                continue
            end = paren_span(blank, j)
            if end is None:
                continue
            args = split_args(original[j + 1 : end])
            line_no = blank.count("\n", 0, start) + 1
            enclosing = func_stack[-1] if func_stack else ("", [], None)
            if name in TASK_APIS and args:
                creates.append((name, args, relpath, line_no, enclosing[0], enclosing[1], original))
            elif name in HANDLER_ARG:
                index = HANDLER_ARG[name]
                if len(args) > index:
                    entry = clean_ident(args[index])
                    if entry:
                        handlers.append(Handler(entry, relpath, line_no))
            i = end + 1
            continue
        i += 1
    return creates, handlers, allows


def iter_sources(root: Path):
    for folder in ("main", "components"):
        base = root / folder
        if not base.is_dir():
            continue
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
            for filename in filenames:
                if filename.endswith((".c", ".cc", ".cpp", ".cxx")):
                    path = Path(dirpath) / filename
                    yield path, path.relative_to(root).as_posix()


def load_sources(root: Path):
    tasks_raw = []
    handlers = []
    allows = []
    texts = {}
    for path, rel in iter_sources(root):
        text = path.read_text(encoding="utf-8", errors="replace")
        texts[rel] = text
        creates, found_handlers, found_allows = scan_file(text, rel)
        tasks_raw.extend(creates)
        handlers.extend(found_handlers)
        allows.extend(found_allows)
    return tasks_raw, handlers, allows, texts


def tasks_from_creates(creates):
    helpers = []
    tasks = []
    for api, args, rel, line, enc_name, enc_params, text in creates:
        entry = clean_ident(args[0]) if args else None
        if not entry:
            continue
        style = TASK_APIS[api]
        if style == "caps":
            kind = "psram" if len(args) >= 7 and caps_are_psram(args[-1], text) else "internal"
        elif style == "static":
            kind = "psram" if any(caps_are_psram(arg, text) for arg in args) else "internal"
        else:
            kind = "internal"
        stack = resolve_int(args[2], text) if len(args) > 2 else None
        rtos_name = string_lit(args[1]) if len(args) > 1 else None
        if entry in enc_params:
            helpers.append((enc_name, enc_params.index(entry), kind, stack, rel, line, text))
            continue
        tasks.append(Task(kind, entry, rtos_name, rel, line, stack))
    if not helpers:
        return tasks
    # One extra pass: call sites of helpers. The helper's caps decide PSRAM vs internal.
    wanted = {helper[0] for helper in helpers}
    for text_rel, text in _HELPER_TEXTS:
        blank = blank_noise(text)
        for name in wanted:
            start = 0
            token = name
            while True:
                idx = blank.find(token, start)
                if idx < 0:
                    break
                start = idx + len(token)
                before_ok = idx == 0 or not (blank[idx - 1].isalnum() or blank[idx - 1] == "_")
                if not before_ok:
                    continue
                j = idx + len(token)
                while j < len(blank) and blank[j] in " \t\n\r":
                    j += 1
                if j >= len(blank) or blank[j] != "(":
                    continue
                end = paren_span(blank, j)
                if end is None:
                    continue
                call_args = split_args(text[j + 1 : end])
                line_no = blank.count("\n", 0, idx) + 1
                for enc_name, param_index, kind, stack, _rel, _line, _text in helpers:
                    if enc_name != name or param_index >= len(call_args):
                        continue
                    entry = clean_ident(call_args[param_index])
                    if not entry:
                        continue
                    rtos_name = string_lit(call_args[1]) if len(call_args) > 1 else None
                    tasks.append(Task(kind, entry, rtos_name, text_rel, line_no, stack))
    return tasks


# Filled by collect() so the helper pass can see every file. Tests set it directly.
_HELPER_TEXTS = []


def collect(root: Path):
    global _HELPER_TEXTS
    creates, handlers, allows, texts = load_sources(root)
    _HELPER_TEXTS = list(texts.items())
    return tasks_from_creates(creates), handlers, allows


class Node:
    def __init__(self, addr, name, qual, source):
        self.addr = addr
        self.name = name
        self.qual = qual
        self.source = source or ""


class Graph:
    def __init__(self):
        self.nodes = {}
        self.edges = defaultdict(set)
        self.by_name = defaultdict(list)
        self.direct_calls = 0
        self.callx = 0
        self.callx_resolved = 0

    def add_node(self, addr, name, qual=None, source=None, header=False):
        node = self.nodes.get(addr)
        if node is None:
            node = Node(addr, name, qual or name, source or "")
            self.nodes[addr] = node
            self.by_name[name].append(node)
            return node
        if header and name and node.name != name:
            bucket = self.by_name.get(node.name, [])
            if node in bucket:
                bucket.remove(node)
            node.name = name
            node.qual = qual or name
            self.by_name[name].append(node)
        elif header and qual:
            node.qual = qual
        if source and not node.source:
            node.source = source
        return node

    def add_edge(self, src, dst):
        if src != dst:
            self.edges[src].add(dst)


def base_sym(symbol: str) -> str:
    return re.sub(r"\+0x[0-9a-fA-F]+$", "", symbol.strip())


def parse_objdump(lines, read_u32, symbols):
    graph = Graph()
    current = None
    saw_insn = False
    pending_src = ""
    lit = {}

    def edge_to(addr, symbol):
        name = func_name(base_sym(symbol)) if symbol else symbols.get(addr, "")
        if not name:
            name = f"sub_{addr:x}"
        if name.startswith("."):
            return
        graph.add_node(addr, name, symbol or name)
        if current is not None:
            graph.add_edge(current, addr)

    for raw in lines:
        line = raw.rstrip("\n")
        src = SRC_RE.match(line.strip())
        if src and ":" not in src.group(1).split("/")[-1].replace(".", "", 1):
            # SRC_RE is strict enough; keep the path for the open function.
            if current is not None and not saw_insn:
                graph.add_node(current, graph.nodes[current].name, source=src.group(1), header=False)
                graph.nodes[current].source = src.group(1)
            else:
                pending_src = src.group(1)
            continue
        header = HEADER_RE.match(line.strip())
        if header:
            addr = int(header.group(1), 16)
            qual = header.group(2)
            name = func_name(qual)
            source = pending_src
            pending_src = ""
            graph.add_node(addr, name, qual, source, header=True)
            current = addr
            saw_insn = False
            lit = {}
            continue
        insn = INSN_RE.match(line)
        if not insn or current is None:
            continue
        saw_insn = True
        pending_src = ""
        mnemonic = insn.group(2).lower()
        operand = insn.group(3).strip()
        if mnemonic in {"l32r", "l32r.n"}:
            match = L32R_RE.search(operand)
            if match:
                # Objdump prints the pool address, then the resolved word in parentheses:
                # l32r a8, 600fe010 <pool> (4000072c <callee>)
                resolved = re.search(r"\(\s*([0-9a-fA-F]+)\s+<(.+)>\s*\)\s*$", operand)
                if resolved:
                    lit[match.group(1)] = (
                        "abs",
                        int(resolved.group(1), 16),
                        base_sym(resolved.group(2)),
                    )
                else:
                    lit[match.group(1)] = ("pool", int(match.group(2), 16), "")
            continue
        if mnemonic in {"mov", "mov.n"}:
            match = MOV_RE.search(operand)
            if match:
                dest, src_reg = match.group(1), match.group(2)
                if src_reg in lit:
                    lit[dest] = lit[src_reg]
                else:
                    lit.pop(dest, None)
            continue
        if mnemonic in CALLX:
            graph.callx += 1
            match = CALLX_RE.match(operand)
            if match and match.group(1) in lit:
                kind, target, symbol = lit[match.group(1)]
                if kind == "pool":
                    target = read_u32(target)
                    symbol = symbols.get(target, "") if target is not None else ""
                if target is not None:
                    graph.callx_resolved += 1
                    edge_to(target, symbol or symbols.get(target, ""))
            continue
        if mnemonic in CALLS or mnemonic in {"j", "jx"}:
            match = SYM_RE.search(operand)
            if match:
                symbol = base_sym(match.group(2))
                if mnemonic in CALLS or not symbol.startswith("."):
                    if mnemonic in CALLS:
                        graph.direct_calls += 1
                    if not symbol.startswith("."):
                        edge_to(int(match.group(1), 16), symbol)
            continue
        # Branches read a register; they do not replace the literal it holds.
        if mnemonic not in BRANCHES and not mnemonic.startswith("b"):
            match = re.match(r"a(\d+)\b", operand, re.I)
            if match:
                lit.pop(match.group(1), None)
    return graph


def unescape_ci(text: str) -> str:
    return (
        text.replace(r"\n", "\n")
        .replace(r"\t", "\t")
        .replace(r"\"", '"')
        .replace(r"\\", "\\")
    )


def parse_ci_file(text: str):
    nodes = {}
    edges = defaultdict(set)
    by_name = defaultdict(list)
    for block in CI_NODE_RE.findall(text):
        title = CI_TITLE_RE.search(block)
        label = CI_LABEL_RE.search(block)
        if not title:
            continue
        title_s = unescape_ci(title.group(1))
        label_s = unescape_ci(label.group(1)) if label else title_s
        first, _, rest = label_s.partition("\n")
        name = func_name(first)
        source = ""
        if rest:
            src = SRC_RE.match(rest.splitlines()[0].strip())
            if src:
                source = src.group(1)
        node = Node(title_s, name, first, source)
        nodes[title_s] = node
        by_name[name].append(node)
    for block in CI_EDGE_RE.findall(text):
        src = CI_SRC_RE.search(block)
        dst = CI_DST_RE.search(block)
        if src and dst:
            edges[unescape_ci(src.group(1))].add(unescape_ci(dst.group(1)))
    graph = Graph()
    graph.nodes = nodes
    graph.edges = edges
    graph.by_name = by_name
    return graph


def merge_ci(graphs):
    merged = Graph()
    for graph in graphs:
        for addr, node in graph.nodes.items():
            merged.nodes[addr] = node
            merged.by_name[node.name].append(node)
        for src, dsts in graph.edges.items():
            merged.edges[src].update(dsts)
    return merged


def load_ci(build: Path):
    graphs = []
    for path in build.rglob("*.ci"):
        try:
            graphs.append(parse_ci_file(path.read_text(encoding="utf-8", errors="replace")))
        except OSError:
            continue
    return merge_ci(graphs) if graphs else None


def load_su(build: Path):
    usage = {}
    for path in build.rglob("*.su"):
        try:
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError:
            continue
        for line in lines:
            match = SU_RE.match(line)
            if not match:
                continue
            base = Path(match.group(1)).name
            name = func_name(match.group(2))
            nbytes = int(match.group(3))
            kind = match.group(4)
            key = (base, name)
            prev = usage.get(key)
            if prev is None or (kind == "static" and nbytes > prev[0]):
                usage[key] = (nbytes, kind)
    return usage


def load_map(path: Path):
    found = {}
    if path is None or not path.is_file():
        return found
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        match = MAP_RE.match(line)
        if not match:
            continue
        addr = int(match.group(1), 16)
        obj = match.group(2)
        found[addr] = obj[: -len(".obj")]
    return found


def apply_map(graph: Graph, mapping):
    for addr, node in graph.nodes.items():
        if not node.source and addr in mapping:
            node.source = mapping[addr]


def source_match(node: Node, relpath: str) -> bool:
    src = node.source.replace("\\", "/")
    rel = relpath.replace("\\", "/")
    if not src:
        return False
    return src.endswith(rel) or Path(src).name == Path(rel).name


def resolve_nodes(graph: Graph, name: str, relpath: str):
    cands = list(graph.by_name.get(name, []))
    if not cands:
        return [], "missing"
    matched = [node for node in cands if source_match(node, relpath)]
    if matched:
        return matched, "ok"
    if len(cands) == 1:
        return cands, "ok"
    if not any(node.source for node in cands):
        return [], "ambiguous"
    return [], "file"


def is_flash(name: str) -> bool:
    return bool(FLASH_SINK.match(name))


def is_event_sink(name: str) -> bool:
    return is_flash(name) or bool(EVENT_SINK.match(name))


def shortest_sinks(graph: Graph, start, pred, limit=16):
    parent = {start: None}
    found = []
    queue = deque([start])
    while queue and len(found) < limit:
        cur = queue.popleft()
        for nxt in graph.edges.get(cur, ()):
            if nxt in parent or nxt not in graph.nodes:
                continue
            parent[nxt] = cur
            if pred(graph.nodes[nxt]) and nxt != start:
                found.append(nxt)
                continue
            queue.append(nxt)
    return found, parent


def path_names(graph: Graph, parent, node):
    out = []
    seen = set()
    while node is not None and node not in seen:
        seen.add(node)
        out.append(graph.nodes[node].name if node in graph.nodes else str(node))
        node = parent.get(node)
    return " -> ".join(reversed(out))


def reaches_name(graph: Graph, start, names) -> bool:
    seen = set()
    queue = deque([start])
    while queue:
        cur = queue.popleft()
        if cur in seen or cur not in graph.nodes:
            continue
        seen.add(cur)
        if graph.nodes[cur].name in names:
            return True
        queue.extend(graph.edges.get(cur, ()))
    return False


def allow_match(allows, kind, entry, sink) -> bool:
    for allow_kind, allow_entry, pattern, _path, _line in allows:
        if allow_kind != kind or allow_entry != entry:
            continue
        if pattern.endswith("*") and sink.startswith(pattern[:-1]):
            return True
        if pattern == sink:
            return True
    return False


def project_frame(node: Node, usage, project_files) -> int:
    base = Path(node.source).name if node.source else ""
    if base not in project_files:
        return 0
    info = usage.get((base, node.name))
    if not info or not str(info[1]).startswith("static"):
        return 0
    return info[0]


def max_project_stack(graph: Graph, start, usage, project_files):
    memo = {}
    visiting = set()

    def walk(addr):
        if addr in memo:
            return memo[addr]
        if addr in visiting or addr not in graph.nodes:
            return 0
        visiting.add(addr)
        own = project_frame(graph.nodes[addr], usage, project_files)
        child = 0
        for nxt in graph.edges.get(addr, ()):
            if nxt in graph.nodes and Path(graph.nodes[nxt].source).name in project_files:
                child = max(child, walk(nxt))
        visiting.remove(addr)
        memo[addr] = own + child
        return memo[addr]

    return walk(start)


def find_tool(name: str):
    # Host binutils objdump cannot read an ESP32-S3 ELF. Prefer the toolchain.
    found = shutil.which(f"xtensa-esp32s3-elf-{name}")
    if found:
        return found
    root = Path.home() / ".espressif" / "tools"
    if root.is_dir():
        hits = sorted(root.glob(f"**/xtensa-esp32s3-elf-{name}"))
        if hits:
            return str(hits[-1])
    return shutil.which(name)


def read_elf_u32(data, loads, addr):
    for vaddr, offset, filesz in loads:
        if vaddr <= addr <= vaddr + filesz - 4:
            file_off = offset + (addr - vaddr)
            return int.from_bytes(data[file_off : file_off + 4], "little")
    return None


def elf_loads(path: Path):
    data = path.read_bytes()
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise SystemExit(f"memory-ci: {path} is not a little-endian 32-bit ELF")
    e_phoff = int.from_bytes(data[28:32], "little")
    e_phentsize = int.from_bytes(data[42:44], "little")
    e_phnum = int.from_bytes(data[44:46], "little")
    loads = []
    for index in range(e_phnum):
        off = e_phoff + index * e_phentsize
        p_type = int.from_bytes(data[off : off + 4], "little")
        if p_type != 1:
            continue
        p_offset = int.from_bytes(data[off + 4 : off + 8], "little")
        p_vaddr = int.from_bytes(data[off + 8 : off + 12], "little")
        p_filesz = int.from_bytes(data[off + 16 : off + 20], "little")
        loads.append((p_vaddr, p_offset, p_filesz))
    return data, loads


def load_nm(nm: str, elf: Path):
    proc = subprocess.run([nm, "-C", "--defined-only", str(elf)], check=False, capture_output=True, text=True)
    if proc.returncode != 0:
        raise SystemExit(proc.stderr.strip() or "nm failed")
    symbols = {}
    for line in proc.stdout.splitlines():
        match = NM_RE.match(line)
        if not match or match.group(2) not in "TtWwIi":
            continue
        addr = int(match.group(1), 16)
        name = func_name(match.group(3))
        symbols.setdefault(addr, name)
    return symbols


def load_objdump(objdump: str, elf: Path, read_u32, symbols):
    proc = subprocess.Popen(
        [objdump, "-d", "-C", "-l", str(elf)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        errors="replace",
    )
    graph = parse_objdump(proc.stdout, read_u32, symbols)
    err = proc.stderr.read()
    code = proc.wait()
    if code != 0:
        raise SystemExit(err.strip() or f"objdump exited {code}")
    return graph


def sdkconfig_hits(paths):
    hits = []
    for path in paths:
        if not path.is_file():
            continue
        for line_no, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            stripped = line.strip()
            for name in BANNED:
                if stripped == f"{name}=y":
                    hits.append((name, path, line_no))
    return hits


def find_elf(build: Path):
    elves = [path for path in build.glob("*.elf") if path.is_file()]
    if not elves:
        return None
    return max(elves, key=lambda path: path.stat().st_size)


def find_map(build: Path, elf: Path):
    stem = build / f"{elf.stem}.map"
    if stem.is_file():
        return stem
    maps = list(build.glob("*.map"))
    return maps[0] if maps else None


def baseline_path_default() -> Path:
    return Path(__file__).resolve().parent / "memory_ci_baseline.txt"


def read_baseline(path: Path):
    if not path.is_file():
        return None
    rows = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        rows.append(stripped)
    return set(rows)


def write_baseline(path: Path, rows):
    body = [
        "# Always-running internal-stack tasks created by main/ and components/.",
        "# One line: rtos-name<TAB>entry<TAB>source. New lines warn; they do not fail CI.",
        "# Regenerate from a build of the tree you want as the baseline:",
        "#   python3 tools/memory_ci.py --write-baseline",
        "",
    ]
    body.extend(sorted(rows))
    body.append("")
    path.write_text("\n".join(body), encoding="utf-8")


def check(root: Path, build: Path, elf: Path, baseline: Path, write_base: bool):
    tasks, handlers, allows = collect(root)
    lines = []
    fails = []
    warnings = []
    project_files = {Path(task.file).name for task in tasks}
    project_files.update(Path(handler.file).name for handler in handlers)

    resolved = [path for path in (root / "sdkconfig", build / "sdkconfig") if path.is_file()]
    if not resolved:
        raise SystemExit(
            f"memory-ci: no resolved sdkconfig at {root / 'sdkconfig'} or {build / 'sdkconfig'}"
        )
    sdk_paths = [root / "sdkconfig.defaults", *resolved]
    sdk_paths.extend(sorted(root.glob("sdkconfig.defaults.*")))
    for name, path, line_no in sdkconfig_hits(sdk_paths):
        fails.append(f"sdkconfig FAIL {name}=y in {path}:{line_no}")

    objdump = find_tool("objdump")
    nm = find_tool("nm")
    if not objdump or not nm:
        raise SystemExit("memory-ci: xtensa-esp32s3-elf-objdump and nm are required (source export.sh)")
    data, loads = elf_loads(elf)
    symbols = load_nm(nm, elf)
    graph = load_objdump(objdump, elf, lambda addr: read_elf_u32(data, loads, addr), symbols)
    apply_map(graph, load_map(find_map(build, elf)))
    if graph.direct_calls + graph.callx_resolved == 0:
        raise SystemExit("memory-ci: disassembly had no calls; refusing to pass")
    if graph.callx >= 20 and graph.callx_resolved * 5 < graph.callx:
        raise SystemExit(
            "memory-ci: resolved "
            f"{graph.callx_resolved}/{graph.callx} Xtensa long calls; refusing to pass"
        )
    lines.append(
        f"elf calls: direct={graph.direct_calls} long={graph.callx_resolved}/{graph.callx}"
    )
    ci = load_ci(build)
    if ci is not None:
        lines.append(f"callgraph-info nodes: {len(ci.nodes)}")
    usage = load_su(build)
    if not usage:
        warnings.append("stack-usage: skipped (no .su files; build with -fstack-usage)")

    graphs = [("elf", graph)]
    if ci is not None and ci.nodes:
        graphs.append(("ci", ci))

    def consider(kind, entry, rel, line_no, pred):
        reported = False
        for graph_name, one in graphs:
            nodes, status = resolve_nodes(one, entry, rel)
            if graph_name == "elf" and status != "ok":
                fails.append(
                    f"{kind} FAIL {entry} {rel}:{line_no} not in the {graph_name} call graph ({status})"
                )
                return
            if status != "ok":
                continue
            for node in nodes:
                found, parent = shortest_sinks(one, node.addr, pred)
                for sink_addr in found:
                    sink = one.nodes[sink_addr].name
                    if allow_match(allows, kind, entry, sink):
                        lines.append(f"ALLOW {kind} {entry} {sink}")
                        continue
                    fails.append(
                        f"{kind} FAIL {entry} {rel}:{line_no} via {graph_name}: "
                        f"{path_names(one, parent, sink_addr)}"
                    )
                    reported = True
            if reported and graph_name == "elf":
                return

    psram = [task for task in tasks if task.kind == "psram"]
    lines.append(f"psram-stack tasks: {len(psram)}")
    for task in psram:
        lines.append(f"  {task.entry} {task.rtos_name} {task.file}:{task.line} stack={task.stack}")
        consider("psram-flash", task.entry, task.file, task.line, lambda node: is_flash(node.name))
    lines.append(f"event handlers: {len(handlers)}")
    for handler in handlers:
        lines.append(f"  {handler.entry} {handler.file}:{handler.line}")
        consider(
            "event-handler",
            handler.entry,
            handler.file,
            handler.line,
            lambda node: is_event_sink(node.name),
        )

    if not any(item.startswith("sdkconfig FAIL") for item in fails):
        lines.append("sdkconfig OK")

    # Stack budgets (warn only), project frames from .su along the ELF graph.
    if usage:
        for task in tasks:
            if task.stack is None:
                continue
            nodes, status = resolve_nodes(graph, task.entry, task.file)
            if status != "ok":
                continue
            for node in nodes:
                estimate = max_project_stack(graph, node.addr, usage, project_files)
                if estimate > task.stack:
                    warnings.append(
                        f"stack {task.entry} {task.file}:{task.line} "
                        f"allocated {task.stack} estimated {estimate} (static project frames)"
                    )

    internal_keys = []
    for task in tasks:
        if task.kind != "internal":
            continue
        nodes, status = resolve_nodes(graph, task.entry, task.file)
        if status != "ok":
            continue
        if any(reaches_name(graph, node.addr, DELETE_NAMES) for node in nodes):
            continue
        internal_keys.append(task.key())
    current = set(internal_keys)
    if write_base:
        write_baseline(baseline, current)
        lines.append(f"wrote baseline {baseline} ({len(current)} tasks)")
    else:
        recorded = read_baseline(baseline)
        if recorded is None:
            warnings.append(f"internal-tasks: no baseline at {baseline}")
        else:
            added = sorted(current - recorded)
            removed = sorted(recorded - current)
            if removed:
                lines.append(f"internal-tasks removed vs baseline: {len(removed)}")
            for row in added:
                warnings.append(f"new always-running internal-stack task {row.replace(chr(9), ' ')}")

    for kind, entry, pattern, path, line_no in allows:
        prefix = pattern[:-1] if pattern.endswith("*") else None
        fired = False
        for item in lines:
            if not item.startswith(f"ALLOW {kind} {entry} "):
                continue
            sink = item.rsplit(" ", 1)[-1]
            if prefix is not None and sink.startswith(prefix):
                fired = True
            elif sink == pattern:
                fired = True
        if not fired:
            warnings.append(f"unused allow {kind} {entry} {pattern} ({path}:{line_no})")

    # Drop the empty placeholder if sdkconfig failed earlier and we also appended OK.
    lines = [line for line in lines if line]
    status = "FAIL" if fails else "PASS"
    print(f"memory-ci: {status}")
    for line in lines:
        print(line)
    for item in fails:
        print(item)
    print(f"warnings: {len(warnings)}")
    for item in warnings:
        print(f"WARN {item}")
    return 1 if fails else 0


def self_test() -> int:
    assert func_name("void {anonymous}::Worker(void*)") == "Worker"
    assert func_name("void (anonymous namespace)::Worker(void*)") == "Worker"
    assert func_name("static constexpr void RunPromote()::<lambda(void*)>::_FUN(void*)") == "_FUN"
    assert func_name("esp_err_t nvs_commit(nvs_handle_t)") == "nvs_commit"
    assert func_name("void app::OnIp(void*, int, void*)") == "OnIp"

    source = r"""
void Worker(void*) {}
void OnIpEvent(void*, int, void*) {}
void boot() {
    xTaskCreatePinnedToCoreWithCaps(Worker, "todoist", 8192, nullptr, 2, nullptr, 0,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                        OnIpEvent, nullptr, nullptr);
}
void Start(void (*fn)(void*)) {
    xTaskCreateWithCaps(fn, "helper", 4096, nullptr, 1, nullptr, MALLOC_CAP_SPIRAM);
}
void Other(void*) {}
void use_helper() { Start(Other); }
// memory-ci-allow: psram-flash Worker nvs_set_* not this test's sink
"""
    blank = blank_noise(source)
    assert "todoist" not in blank and len(blank) == len(source)
    global _HELPER_TEXTS
    _HELPER_TEXTS = [("main/demo.cpp", source)]
    creates, handlers, allows = scan_file(source, "main/demo.cpp")
    tasks = tasks_from_creates(creates)
    psram = sorted(task.entry for task in tasks if task.kind == "psram")
    assert psram == ["Other", "Worker"], psram
    assert [handler.entry for handler in handlers] == ["OnIpEvent"]
    assert allows and allows[0][2] == "nvs_set_*"

    dump = """
00000010 <Worker(void*)>:
main/demo.cpp:2
  10:\t00a126 \tl32r\ta0, 00000040
  13:\t0000c0 \tcallx8\ta0
00000020 <OnIpEvent(void*, int, void*)>:
main/demo.cpp:3
  20:\tff0011 \tcall8\t00000030 <httpd_start>
00000030 <httpd_start>:
  30:\t000000 \tret
00000050 <nvs_commit>:
  50:\t000000 \tret
"""
    image = {0x40: 0x50}

    def read_u32(addr):
        return image.get(addr)

    graph = parse_objdump(dump.splitlines(), read_u32, {0x50: "nvs_commit"})
    assert graph.callx_resolved == 1, graph.callx_resolved
    worker = graph.by_name["Worker"][0]
    found, parent = shortest_sinks(graph, worker.addr, lambda node: is_flash(node.name))
    assert found and graph.nodes[found[0]].name == "nvs_commit"
    assert "nvs_commit" in path_names(graph, parent, found[0])
    handler = graph.by_name["OnIpEvent"][0]
    found, _parent = shortest_sinks(graph, handler.addr, lambda node: is_event_sink(node.name))
    assert graph.nodes[found[0]].name == "httpd_start"
    assert allow_match(allows, "psram-flash", "Worker", "nvs_set_str")
    assert not allow_match(allows, "psram-flash", "Worker", "nvs_commit")

    clean = parse_objdump(
        [
            "00000010 <Worker(void*)>:",
            "main/demo.cpp:2",
            "  10:\t000000 \tcall8\t00000020 <puts>",
            "00000020 <puts>:",
        ],
        lambda _addr: None,
        {},
    )
    found, _parent = shortest_sinks(clean, clean.by_name["Worker"][0].addr, lambda node: is_flash(node.name))
    assert found == []

    deferred = parse_ci_file(
        r'''
graph: { title: "t.cpp"
node: { title: "lambda" label: "static void Run()::<lambda(void*)>::_FUN(void*)\nt.cpp:3:1" }
node: { title: "nvs_commit" label: "void nvs_commit()\nt.cpp:1:1" }
edge: { sourcename: "lambda" targetname: "nvs_commit" }
node: { title: "Run" label: "void Worker(void*)\nt.cpp:2:1" }
node: { title: "Defer" label: "int Defer()\nt.cpp:1:1" }
edge: { sourcename: "Run" targetname: "Defer" }
}
'''
    )
    # The label's function name is Worker; the lambda is a different node and is not a callee.
    assert deferred.by_name["Worker"]
    found, _parent = shortest_sinks(
        deferred, deferred.by_name["Worker"][0].addr, lambda node: is_flash(node.name)
    )
    assert found == []
    xtensa = """
00000000 <Worker>:
   0:\t004136         \tentry\ta1, 32
   3:\t000081         \tl32r\ta8, 00000040
   6:\t0008e0         \tcallx8\ta8
   9:\tf01d       \tretw.n

0000000c <puts>:
   c:\t000000         \tretw.n

00000050 <nvs_commit>:
  50:\t000000         \tretw.n
"""
    xt = parse_objdump(xtensa.splitlines(), lambda addr: {0x40: 0x50}.get(addr), {})
    assert xt.callx_resolved == 1, (xt.callx, xt.callx_resolved)
    assert xt.by_name["Worker"]
    found, _parent = shortest_sinks(xt, xt.by_name["Worker"][0].addr, lambda node: is_flash(node.name))
    assert found and xt.nodes[found[0]].name == "nvs_commit"
    print("memory-ci self-test: PASS")
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="Check PSRAM-stack flash writes and sys_evt work.")
    parser.add_argument("--source", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--build", type=Path, default=None)
    parser.add_argument("--elf", type=Path, default=None)
    parser.add_argument("--baseline", type=Path, default=baseline_path_default())
    parser.add_argument("--write-baseline", action="store_true")
    parser.add_argument("--list", action="store_true", help="print tasks and handlers, no build")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    root = args.source.resolve()
    if args.list:
        tasks, handlers, _allows = collect(root)
        for task in tasks:
            print(f"{task.kind}\t{task.entry}\t{task.rtos_name}\t{task.file}:{task.line}\t{task.stack}")
        for handler in handlers:
            print(f"handler\t{handler.entry}\t{handler.file}:{handler.line}")
        return 0
    build = (args.build or (root / "build")).resolve()
    elf = args.elf.resolve() if args.elf else find_elf(build)
    if elf is None:
        raise SystemExit(f"memory-ci: no ELF under {build}")
    return check(root, build, elf, args.baseline, args.write_baseline)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except BrokenPipeError:
        sys.exit(0)
