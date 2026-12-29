"""Write the versioned declaration that ships with the release."""

import argparse
import json
from pathlib import Path
import re

PACKAGES = {"importer:" + key for key in ("GIMI", "HIMI", "WWMI", "ZZMI", "EFMI", "SRMI", "APMI")}
COMPONENTS = PACKAGES | {"xxmi-libs", "nahida-desktop"}
NUMBER = r"(?:0|[1-9][0-9]*)"
BASE = rf"{NUMBER}\.{NUMBER}\.{NUMBER}"
IDENTIFIER = rf"(?:{NUMBER}|[0-9a-zA-Z-]*[a-zA-Z-][0-9a-zA-Z-]*)"
SEMVER = rf"{BASE}(?:-{IDENTIFIER}(?:\.{IDENTIFIER})*)?(?:\+[0-9a-zA-Z-]+(?:\.[0-9a-zA-Z-]+)*)?"


def unique_object(pairs):
    obj = dict(pairs)
    if len(pairs) != len(obj):
        raise ValueError("duplicate compatibility field")
    return obj


def features(values):
    return (isinstance(values, list)
            and all(isinstance(item, str) and re.fullmatch(r"[a-z][a-z0-9_]*", item) for item in values)
            and len(set(values)) == len(values))


def valid_version(value, target, *, release=False):
    if not isinstance(value, str):
        return False
    if target in PACKAGES and (not release or target != "importer:APMI"):
        revision = re.fullmatch(rf"{BASE}\.({NUMBER})", value)
        if revision:
            minimum = 1 if release else 0
            return minimum <= int(revision[1]) < 2**63
        if release:
            return False
    return re.fullmatch(SEMVER, value) is not None


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("repository")
parser.add_argument("version")
parser.add_argument("output", type=Path)
args = parser.parse_args()
owner, repo = args.repository.split("/")
component = {"XXMI-Libs-Package-Forked": "xxmi-libs", "nahida-desktop": "nahida-desktop"}.get(repo)
if not component and repo.endswith("-Package"):
    component = "importer:" + repo.removesuffix("-Package")
if owner != "myparsleycat" or component not in COMPONENTS:
    parser.error("unknown repository")
if not valid_version(args.version, component, release=True):
    parser.error("invalid release version")

source = Path(__file__).resolve().parents[1] / "compatibility.json"
data = json.loads(source.read_text(encoding="utf-8"), object_pairs_hook=unique_object)
if (not isinstance(data, dict) or data.keys() != {"schema", "component", "source", "provides", "requires"}
        or type(data["schema"]) is not int or data["schema"] != 1
        or data["component"] != component or data["source"] != owner
        or not features(data["provides"]) or not isinstance(data["requires"], list)):
    parser.error("invalid compatibility declaration")
for rule in data["requires"]:
    if not isinstance(rule, dict) or rule.keys() - {"target", "whenSource", "source", "minVersion", "features"}:
        parser.error("invalid requirement")
    target = rule.get("target")
    if (not isinstance(target, str) or target not in COMPONENTS or target == component
            or (component in PACKAGES and target in PACKAGES)):
        parser.error("invalid requirement target")
    for key in ("source", "whenSource"):
        if key in rule and (not isinstance(rule[key], str) or not re.fullmatch(r"[a-z0-9]+", rule[key])):
            parser.error("invalid requirement source")
    if "minVersion" in rule and not valid_version(rule["minVersion"], target):
        parser.error("invalid minimum version")
    if (not features(rule.get("features", []))
            or not (rule.get("source") or rule.get("minVersion") or rule.get("features"))):
        parser.error("invalid or empty constraint")

data["version"] = args.version
encoded = (json.dumps(data, indent=2) + "\n").encode("utf-8")
if len(encoded) > 65536 or args.output.resolve() == source:
    parser.error("invalid declaration size or destination")
args.output.write_bytes(encoded)
