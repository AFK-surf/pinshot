from collections import Counter
from pathlib import Path
import re

root = Path(__file__).resolve().parents[1]
src = root / "src"
table = (src / "i18n.pion").read_text(encoding="utf-8")
keys = Counter(re.findall(r'^\s*m\["([^"]+)"\]\s*=', table, re.MULTILINE))
errors = [f"duplicate translation: {key}" for key, count in keys.items() if count > 1]
literals = set(re.findall(r'"([^"\n]*)"', table.split("fn make_en_words")[0]))
for path in sorted(src.glob("*.pion")):
    if path.name == "i18n.pion":
        continue
    code = path.read_text(encoding="utf-8")
    literals.update(re.findall(r'"([^"\n]*)"', code))
    for match in re.finditer(r'\btrn?\(\s*"([^"\n]+)"', code):
        key = match[1]
        if re.search(r"[一-鿿]", key) and key not in keys:
            errors.append(f"{path.name}: missing translation: {key}")
    if path.name != "motion.pion" and "motion::tween(" in code:
        errors.append(f"{path.name}: use motion_tween()")

for path in (root / "native").iterdir():
    if path.suffix in {".c", ".cpp", ".m", ".h"}:
        literals.update(re.findall(r'"([^"\n]*)"', path.read_text(encoding="utf-8")))
errors.extend(f"unused translation: {key}" for key in keys if key not in literals)
if errors:
    raise SystemExit("\n".join(errors))
print(f"{len(keys)} translation keys checked")
