"""Checks the translations in src/core/lang.inc: every text the app shows through
tr() is there, nothing is left over, and the % formats agree in all languages.
Usage: python scripts/check-texts.py   (--missing prints only what is missing)"""
import glob
import os
import re
import sys

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
STRING = r'"(?:[^"\\]|\\.)*"'
STRINGS = rf"{STRING}(?:\s*{STRING})*"
LANGUAGES = "sk cs de pl fr es it".split()


def text(literals):
    return "".join(part[1:-1] for part in re.findall(STRING, literals))


def formats(s):
    return re.findall(r"%[-+ #0-9.*]*(?:l|ll|z)?[a-zA-Z%]", s)


used = set()
for path in glob.glob(os.path.join(root, "src", "*", "*.c")):
    with open(path, encoding="utf-8") as f:
        source = f.read()
    for match in re.finditer(r"\btr\(\s*(.)", source):
        if match[1] == '"':
            used.add(text(re.match(STRINGS, source[match.start(1):])[0]))

with open(os.path.join(root, "src", "core", "lang.inc"), encoding="utf-8") as f:
    entries = re.findall(rf"^T\(((?:\s*{STRINGS}\s*,?)+)\s*\)$", re.sub(r"/\*.*?\*/", "", f.read(), flags=re.S), re.M)
known = {}
problems = []
for entry in entries:
    parts = [text(p) for p in re.findall(STRINGS, entry)]
    if parts[0] in known:
        problems.append(f"twice: {parts[0]}")
    known[parts[0]] = parts[1:]
    if len(parts) != len(LANGUAGES) + 1:
        problems.append(f"{len(parts) - 1} translations: {parts[0]}")
    for language, translation in zip(LANGUAGES, parts[1:]):
        if not translation:
            problems.append(f"{language} is empty: {parts[0]}")
        if formats(translation) != formats(parts[0]):
            problems.append(f"{language} has other formats: {parts[0]}")

missing = sorted(used - known.keys())
if "--missing" in sys.argv:
    print("\n".join(missing))
    sys.exit()
problems += [f"not translated: {t}" for t in missing]
problems += [f"not used: {t}" for t in known if t not in used]
print("\n".join(problems) or f"{len(known)} texts in {len(LANGUAGES)} languages are fine")
sys.exit(1 if problems else 0)
