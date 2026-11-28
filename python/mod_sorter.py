"""Discover literal mod manifests and resolve a deterministic dependency order."""

import ast
import difflib
import os
import re
import sys
from collections import deque
from pathlib import Path


def get_mod_info(filepath):
    path = Path(filepath)
    try:
        source = path.read_text(encoding="utf-8")
    except FileNotFoundError:
        return None
    if "MOD_INFO" not in source:
        return None
    tree = ast.parse(source, filename=str(path))
    for node in tree.body:
        value = None
        if isinstance(node, ast.Assign) and len(node.targets) == 1:
            target = node.targets[0]
            if isinstance(target, ast.Name) and target.id == "MOD_INFO":
                value = node.value
        elif isinstance(node, ast.AnnAssign) and isinstance(node.target, ast.Name):
            if node.target.id == "MOD_INFO":
                value = node.value
        if value is None:
            continue
        try:
            info = ast.literal_eval(value)
        except (ValueError, TypeError) as error:
            raise ValueError(f"{path}: MOD_INFO must be a literal dictionary") from error
        if not isinstance(info, dict):
            raise ValueError(f"{path}: MOD_INFO must be a dictionary")
        if not isinstance(info.get("enabled", True), bool):
            raise ValueError(f"{path}: MOD_INFO.enabled must be a boolean")
        mod_id = info.get("id")
        if not isinstance(mod_id, str) or not mod_id:
            raise ValueError(f"{path}: MOD_INFO.id must be a nonempty string")
        dependencies = info.get("dependencies", [])
        if not isinstance(dependencies, (list, tuple)) or any(
            not isinstance(dep, str) or not dep for dep in dependencies
        ):
            raise ValueError(f"{path}: MOD_INFO.dependencies must contain requirement strings")
        return {**info, "dependencies": list(dict.fromkeys(dependencies))}
    return None


def _search_dirs(mods_dir):
    """The primary mods directory, plus any directories listed in
    `HLMOD_EXTRA_MODS` (`os.pathsep`-separated), so a mod's own source can
    live in its own project directory instead of inside the game's `mods/`.
    Every directory is added to `sys.path` so `import_module` can find
    mods placed directly in it, exactly as the primary directory already is."""
    dirs = [mods_dir]
    extra = os.environ.get("HLMOD_EXTRA_MODS", "")
    dirs.extend(path for path in extra.split(os.pathsep) if path)
    for path in dirs:
        if path not in sys.path:
            sys.path.append(path)
    return dirs


# --- versions and requirements ------------------------------------------------
#
# Self-contained on purpose: this runs before any third-party package is
# importable, so there is no `packaging`. Grammar (PEP 440-like):
#
#   requirement := ["?"] mod-id [ specifier ("," specifier)* ]
#   specifier   := ("==" | "!=" | ">=" | "<=" | ">" | "<" | "~=") version
#   version     := N(.N)* [("a"|"b"|"rc") [N]] [".post" N] [".dev" N]
#                  ("alpha", "beta", "c", "pre", "preview" are accepted spellings)
#
# `==1.2.*` / `!=1.2.*` match a release prefix; `~=1.2` means `>=1.2,==1.*`.
# Ordering: 1.0.dev1 < 1.0a1 < 1.0b1 < 1.0rc1 < 1.0 < 1.0.post1; trailing
# zeros do not matter (1.0 == 1). Pre-releases compare plainly (unlike pip,
# `<1` accepts 1.0rc1).

_VERSION_RE = re.compile(
    r"""^\s*v?(?P<release>\d+(?:\.\d+)*)
    (?:[-_.]?(?P<pre>alpha|a|beta|b|preview|pre|rc|c)[-_.]?(?P<pre_n>\d*))?
    (?:[-_.]?(?:post|rev|r)[-_.]?(?P<post>\d*))?
    (?:[-_.]?dev[-_.]?(?P<dev>\d*))?
    (?:\+[A-Za-z0-9.]+)?\s*$""",
    re.VERBOSE | re.IGNORECASE,
)
_PRE_RANK = {"a": 0, "alpha": 0, "b": 1, "beta": 1, "c": 2, "rc": 2, "pre": 2, "preview": 2}
_OPERATORS = ("==", "!=", ">=", "<=", "~=", ">", "<")
_SPECIFIER_RE = re.compile(r"^(==|!=|>=|<=|~=|>|<)\s*(\S+)$")
_BIG = 1 << 60


class VersionError(ValueError):
    pass


def parse_version(text):
    """Return a comparable key for `text`; raise VersionError when malformed."""
    match = _VERSION_RE.match(text) if isinstance(text, str) else None
    if match is None:
        raise VersionError(f"invalid version {text!r}")
    release = [int(part) for part in match["release"].split(".")]
    while len(release) > 1 and release[-1] == 0:
        release.pop()
    pre_letter = match["pre"]
    has_post = _group_present(match, "post")
    has_dev = _group_present(match, "dev")
    if pre_letter:
        pre = (_PRE_RANK[pre_letter.lower()], int(match["pre_n"] or 0))
    elif has_dev and not has_post:
        pre = (-1, 0)  # 1.0.dev1 sorts before 1.0a1
    else:
        pre = (3, 0)
    post = int(match["post"] or 0) if has_post else -1
    dev = int(match["dev"] or 0) if has_dev else _BIG
    return (tuple(release), pre, post, dev)


def _group_present(match, name):
    return match.start(name) != -1


def _release(text):
    return list(parse_version(text)[0])


def parse_specifier(text):
    """One `<op><version>` clause -> (operator, version text, prefix-wildcard?)."""
    match = _SPECIFIER_RE.match(text.strip())
    if match is None:
        raise VersionError(f"invalid version specifier {text.strip()!r} (expected e.g. >=1.2)")
    operator, version = match.groups()
    wildcard = version.endswith(".*")
    if wildcard:
        if operator not in ("==", "!="):
            raise VersionError(f"wildcard versions only work with == and !=: {text.strip()!r}")
        version = version[:-2]
    if operator == "~=" and len(_release(version)) < 2:
        raise VersionError(f"~= needs at least two version parts: {text.strip()!r}")
    parse_version(version)
    return operator, version, wildcard


def _specifier_matches(operator, version, wildcard, candidate):
    key = parse_version(candidate)
    target = parse_version(version)
    if wildcard:
        prefix = _release(version)
        # Compare against the unpadded release: 1.2.* matches 1.2 and 1.2.7.
        release = list(key[0]) + [0] * (len(prefix) - len(key[0]))
        matched = release[: len(prefix)] == prefix
        return matched if operator == "==" else not matched
    if operator == "==":
        return key == target
    if operator == "!=":
        return key != target
    if operator == ">=":
        return key >= target
    if operator == ">":
        return key > target
    if operator == "<=":
        return key <= target
    if operator == "<":
        return key < target
    # ~=: >= version and == (version minus its last part).*
    prefix = _release(version)
    prefix = prefix[:-1] if len(prefix) > 1 else prefix
    padded = list(key[0]) + [0] * (len(prefix) - len(key[0]))
    return key >= target and padded[: len(prefix)] == prefix


class Requirement:
    """A parsed `dependencies` entry."""

    def __init__(self, raw):
        self.raw = raw
        text = raw.strip()
        self.optional = text.startswith("?")
        if self.optional:
            text = text[1:].lstrip()
        match = re.match(r"^([^\s=!<>~,?]+)\s*(.*)$", text)
        if match is None:
            raise VersionError(f"invalid dependency {raw!r}")
        self.id = match[1]
        rest = match[2].strip()
        self.specifiers = []
        if rest:
            for clause in rest.split(","):
                self.specifiers.append(parse_specifier(clause))

    @property
    def constraint(self):
        return ",".join(f"{op}{ver}{'.*' if wild else ''}" for op, ver, wild in self.specifiers)

    def describe(self):
        return f"{self.id}{self.constraint}"

    def accepts(self, version):
        return all(_specifier_matches(op, ver, wild, version) for op, ver, wild in self.specifiers)


def version_satisfies(version, requirement_text):
    """True when `version` satisfies a bare constraint such as ">=0.3,<1"."""
    return Requirement("x" + requirement_text).accepts(version)


# --- discovery ----------------------------------------------------------------

def _search_dirs(mods_dir):
    """The primary mods directory, plus any directories listed in
    `HLMOD_EXTRA_MODS` (`os.pathsep`-separated), so a mod's own source can
    live in its own project directory instead of inside the game's `mods/`.
    Every directory is added to `sys.path` so `import_module` can find
    mods placed directly in it, exactly as the primary directory already is."""
    dirs = [mods_dir]
    extra = os.environ.get("HLMOD_EXTRA_MODS", "")
    dirs.extend(path for path in extra.split(os.pathsep) if path)
    for path in dirs:
        if path not in sys.path:
            sys.path.append(path)
    return dirs


def find_mods(mods_dir, invalid=None):
    """Discover manifests. With `invalid` (a list), unreadable manifests are
    appended to it as `{"name", "error"}` instead of raising."""
    found = []
    for search_dir in _search_dirs(mods_dir):
        for path in sorted(Path(search_dir).iterdir()):
            if path.name.startswith("_") or path.name == "stubs":
                continue
            if path.is_dir():
                source, name = path / "__init__.py", path.name
            elif path.suffix == ".py":
                source, name = path, path.stem
            else:
                continue
            try:
                info = get_mod_info(source)
            except (ValueError, SyntaxError, UnicodeDecodeError) as error:
                if invalid is None:
                    raise
                invalid.append({"name": name, "error": str(error)})
                continue
            if info is not None:
                found.append({"info": info, "name": name})
    return found


# --- resolution ---------------------------------------------------------------

_PSEUDO_ID = "hlmod"


def _version_of(item):
    version = item["info"].get("version")
    return version if isinstance(version, str) and version else None


def _suggest(dep_id, known):
    close = difflib.get_close_matches(dep_id, sorted(known), n=1, cutoff=0.6)
    return close[0] if close else None


def _check(requirement, target_id, target_version):
    """None when satisfied, else a human reason."""
    if not requirement.specifiers:
        return None
    label = "hlmod" if target_id == _PSEUDO_ID else target_id
    if target_version is None:
        return f"needs {requirement.describe()} but {label} declares no version"
    try:
        ok = requirement.accepts(target_version)
    except VersionError:
        return f"needs {requirement.describe()} but {label} has an unparseable version {target_version!r}"
    if ok:
        return None
    too_old = any(
        not _specifier_matches(op, ver, wild, target_version) and parse_version(target_version) < parse_version(ver)
        for op, ver, wild in requirement.specifiers
    )
    if too_old:
        hint = f"update {label}"
    else:
        hint = f"{label} is newer than this mod supports; update the mod or install an older {label}"
    return f"needs {requirement.describe()} but {label} {target_version} is installed; {hint}"


def _find_cycle(members, edges):
    """A cycle path (list of ids, first == last) within `members`."""
    members = set(members)
    start = sorted(members)[0]
    path, seen = [start], {start: 0}
    node = start
    while True:
        nxt = next(dep for dep in sorted(edges[node]) if dep in members)
        if nxt in seen:
            return path[seen[nxt]:] + [nxt]
        seen[nxt] = len(path)
        path.append(nxt)
        node = nxt


def _sccs(nodes, edges):
    """Strongly connected components with a cycle (size > 1 or a self-edge)."""
    index, low, on_stack, stack, result = {}, {}, set(), [], []
    counter = [0]

    def visit(node):
        index[node] = low[node] = counter[0]
        counter[0] += 1
        stack.append(node)
        on_stack.add(node)
        for dep in sorted(edges[node]):
            if dep not in index:
                visit(dep)
                low[node] = min(low[node], low[dep])
            elif dep in on_stack:
                low[node] = min(low[node], index[dep])
        if low[node] == index[node]:
            component = []
            while True:
                member = stack.pop()
                on_stack.discard(member)
                component.append(member)
                if member == node:
                    break
            if len(component) > 1 or node in edges[node]:
                result.append(component)

    for node in sorted(nodes):
        if node not in index:
            visit(node)
    return result


def _reaches(edges, start, goal):
    stack, seen = [start], set()
    while stack:
        node = stack.pop()
        if node == goal:
            return True
        if node in seen:
            continue
        seen.add(node)
        stack.extend(edges.get(node, ()))
    return False


def resolve(mods_dir, hlmod_version=None):
    """Discover, validate and order mods; see `resolve_mod_order`."""
    invalid = []
    mods, files = {}, {}
    disabled, duplicates = set(), {}
    for item in find_mods(mods_dir, invalid):
        info = item["info"]
        if not info.get("enabled", True):
            print(f"    -> Skipping disabled mod: {info['id']!r}")
            disabled.add(info["id"])
            continue
        mod_id = info["id"]
        files.setdefault(mod_id, []).append(item["name"])
        if mod_id in mods or mod_id in duplicates:
            duplicates.setdefault(mod_id, [mods[mod_id]["name"]] if mod_id in mods else []).append(item["name"])
            mods.pop(mod_id, None)
        else:
            mods[mod_id] = item

    problems = {}  # id -> own reasons (list of str)
    failed_on = {}  # id -> ids of skipped hard dependencies it relies on
    notes = []
    skipped_info = []  # in discovery order for stable output
    requirements = {}  # id -> list[Requirement]
    pseudo = {_PSEUDO_ID: hlmod_version} if hlmod_version else {}
    all_ids = set(mods) | disabled | set(duplicates) | set(pseudo)

    def problem(mod_id, text):
        problems.setdefault(mod_id, []).append(text)

    if _PSEUDO_ID in mods:
        problem(_PSEUDO_ID, f"the id {_PSEUDO_ID!r} is reserved for the hlmod runtime")
    for mod_id, item in mods.items():
        parsed = []
        for raw in item["info"]["dependencies"]:
            try:
                parsed.append(Requirement(raw))
            except VersionError as error:
                problem(mod_id, f"bad dependency {raw!r}: {error}")
        requirements[mod_id] = parsed

    def lookup(dep_id):
        if dep_id in mods:
            return _version_of(mods[dep_id])
        return pseudo.get(dep_id)

    # Own problems: missing / duplicate / wrong version of direct dependencies.
    for mod_id, parsed in requirements.items():
        for requirement in parsed:
            dep = requirement.id
            present = dep in mods or dep in pseudo
            if dep in duplicates:
                if not requirement.optional:
                    problem(mod_id, f"needs {requirement.describe()} but mod id {dep!r} is defined by several "
                                    f"files: {', '.join(duplicates[dep])}")
                continue
            if not present:
                if requirement.optional:
                    continue
                text = f"needs {requirement.describe()} which is not installed"
                if dep in disabled:
                    text += " (it is installed but disabled: set enabled to True in its MOD_INFO)"
                else:
                    close = _suggest(dep, all_ids - {mod_id})
                    if close:
                        text += f" (did you mean {close!r}?)"
                    elif dep == _PSEUDO_ID:
                        text += " (this hlmod build did not report a version)"
                problem(mod_id, text)
                continue
            if dep == mod_id:
                continue  # self-dependency is reported as a cycle
            reason = _check(requirement, dep, lookup(dep))
            if reason is None:
                continue
            if requirement.optional:
                notes.append(f"mod {mod_id!r}: optional dependency not used: {reason.replace('needs', 'wants', 1)}")
            else:
                problem(mod_id, reason)
    skipped = set(problems) & set(mods)  # the reserved-id problem hangs off a real mod

    def propagate():
        changed = True
        while changed:
            changed = False
            for mod_id, parsed in requirements.items():
                if mod_id in skipped:
                    continue
                for requirement in parsed:
                    if requirement.optional or requirement.id == mod_id:
                        continue
                    if requirement.id in skipped:
                        skipped.add(mod_id)
                        failed_on.setdefault(mod_id, []).append(requirement.id)
                        changed = True
                    # a dependency skipped later is picked up by the next sweep

    propagate()
    # Hard dependency cycles among the survivors.
    cycles = []
    edges = {
        mod_id: {r.id for r in parsed if not r.optional and r.id in mods}
        for mod_id, parsed in requirements.items()
        if mod_id not in skipped
    }
    for component in _sccs(edges, edges):
        path = _find_cycle(component, edges)
        cycles.append(path)
        for member in component:
            skipped.add(member)
            problem(member, "is part of a dependency cycle: " + " -> ".join(path))
    if cycles:
        propagate()

    # Final graph: hard edges plus optional edges to surviving, compatible mods.
    deps = {mod_id: [] for mod_id in mods if mod_id not in skipped}
    resolved = {mod_id: {} for mod_id in deps}
    for mod_id in deps:
        optional_edges = []
        for requirement in requirements[mod_id]:
            dep = requirement.id
            if dep in pseudo and dep not in mods:
                resolved[mod_id][dep] = pseudo[dep]
            elif dep in deps:
                if requirement.optional:
                    if _check(requirement, dep, lookup(dep)) is None:
                        optional_edges.append(dep)
                elif dep not in deps[mod_id]:
                    deps[mod_id].append(dep)
        deps[mod_id] = (deps[mod_id], optional_edges)
    graph = {mod_id: set(hard) for mod_id, (hard, _) in deps.items()}
    for mod_id, (hard, optional_edges) in deps.items():
        for dep in optional_edges:
            if _reaches(graph, dep, mod_id):
                notes.append(f"mod {mod_id!r}: optional dependency {dep!r} ignored (it would form a cycle)")
            else:
                graph[mod_id].add(dep)
    for mod_id, (hard, optional_edges) in deps.items():
        for dep in hard + optional_edges:
            if dep in graph[mod_id]:
                resolved[mod_id][dep] = lookup(dep)
    final_deps = {
        mod_id: [dep for dep in hard + optional_edges if dep in graph[mod_id]]
        for mod_id, (hard, optional_edges) in deps.items()
    }

    # Skipped records.
    def explain(mod_id, depth=0):
        reasons = list(problems.get(mod_id, ()))
        for dependency in failed_on.get(mod_id, ()):
            inner = explain(dependency, depth + 1)
            reasons.append(f"needs {dependency!r}, which is skipped: " + "; ".join(inner))
        return reasons

    for mod_id, item in mods.items():
        if mod_id not in skipped:
            continue
        skipped_info.append({
            "id": mod_id,
            "name": item["name"],
            "version": _version_of(item),
            "reasons": explain(mod_id),
            "requires_skipped": list(dict.fromkeys(failed_on.get(mod_id, ()))),
        })
    for mod_id, names in duplicates.items():
        skipped_info.append({"id": mod_id, "name": names[0], "version": None, "requires_skipped": [],
                             "reasons": [f"duplicate mod id; defined by {', '.join(names)}"]})
    for entry in invalid:
        skipped_info.append({"id": None, "name": entry["name"], "version": None, "requires_skipped": [],
                             "reasons": [entry["error"]]})

    # Dependency order: Kahn, deterministic (discovery order).
    order = []
    survivors = [mod_id for mod_id in mods if mod_id not in skipped]
    indegree = {mod_id: len(graph[mod_id]) for mod_id in survivors}
    dependents = {mod_id: [] for mod_id in survivors}
    for mod_id in survivors:
        for dep in graph[mod_id]:
            dependents[dep].append(mod_id)
    ready = deque(mod_id for mod_id in survivors if not indegree[mod_id])
    while ready:
        mod_id = ready.popleft()
        item = mods[mod_id]
        order.append({
            "id": mod_id,
            "name": item["name"],
            "dependencies": final_deps[mod_id],
            "version": _version_of(item),
            "requirements": list(item["info"]["dependencies"]),
            "resolved": resolved[mod_id],
        })
        for dependent in dependents[mod_id]:
            indegree[dependent] -= 1
            if not indegree[dependent]:
                ready.append(dependent)
    assert len(order) == len(survivors)

    report = format_report(skipped_info, notes, duplicates, files)
    fatal = "modcore" in skipped or "modcore" in duplicates
    return {
        "status": "error" if fatal else "ok",
        "order": order,
        "skipped": skipped_info,
        "notes": notes,
        "report": report,
        "message": report + "\nThe framework mod 'modcore' cannot be loaded; aborting." if fatal else "",
    }


def format_report(skipped_info, notes, duplicates=None, files=None):
    if not skipped_info and not notes:
        return ""
    lines = []
    if skipped_info:
        lines.append(f"{len(skipped_info)} mod(s) skipped because their requirements are not met:")
        for entry in skipped_info:
            label = repr(entry["id"]) if entry["id"] else "<unreadable>"
            version = f" {entry['version']}" if entry.get("version") else ""
            lines.append(f"  mod {label}{version} ({entry['name']}):")
            lines.extend(f"    - {reason}" for reason in entry["reasons"])
    for note in notes:
        lines.append(f"  note: {note}")
    return "\n".join(lines)


def resolve_mod_order(mods_dir, hlmod_version=None):
    """Return `{"status": "ok"|"error", "order": [...], "skipped": [...], "notes": [...],
    "report": str, "message": str}`. "error" only when the framework mod
    `modcore` cannot load; any other mod with unmet requirements is skipped
    (with its dependents) and listed in `skipped`/`report`."""
    return resolve(mods_dir, hlmod_version)
