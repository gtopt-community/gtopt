# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Controller model catalog and text classifier.

Two kinds of evidence come out of an annex text:

* **names** -- a standard model named outright (``ESST1A``, ``IEEEG1``,
  ``PSS2B`` ...; PowerFactory built-ins read ``avr_ESST1A``,
  ``gov_HYGOV``, ``pss_STAB2A``), or the title of a PowerFactory frame
  (``vco_RALCO: Regulador de Voltage Automático``) when the model is a
  custom ElmDsl;
* **structure** -- keywords of the block diagram and the text (static
  thyristor bridge, brushless exciter, PI/PID, rate feedback, water
  inertia ``Tw``, two-input PSS ...), used to propose the *closest*
  standard model of a custom one.

Every guess carries the rule that made it, so a reviewer can check it.
"""

from __future__ import annotations

import re
from collections import Counter
from dataclasses import dataclass, field

from cen_controles._sheets import fold

EXC, GOV, PSS = "exciter", "governor", "pss"
KINDS = (EXC, GOV, PSS)

#: Standard (PSS/E / IEEE 421.5 / IEEE PES TR1) models by kind.
STANDARD: dict[str, tuple[str, ...]] = {
    EXC: (
        "ESST1A", "ESST2A", "ESST3A", "ESST4B", "ESST5B", "ESST6B", "ESST7B",
        "ESST8C", "ESST9B", "ESST10C", "EXST1", "EXST2", "EXST3", "ESAC1A",
        "ESAC2A", "ESAC3A", "ESAC4A", "ESAC5A", "ESAC6A", "ESAC7B", "ESAC8B",
        "EXAC1", "EXAC2", "EXAC3", "EXAC4", "ESDC1A", "ESDC2A", "ESDC4B",
        "EXDC2", "IEEET1", "IEEET2", "IEEET3", "IEEET4", "IEEET5", "IEEEX1",
        "IEEEX2", "IEEEX3", "IEEEX4", "IEEEX5", "SEXS", "SCRX", "EXPIC1",
        "REXS", "EXELI", "URST5T", "BBSEX1", "EXNEBB", "EXNI", "ESURRY",
    ),
    GOV: (
        "IEEEG1", "IEEEG2", "IEEEG3", "IEEEG4", "TGOV1", "TGOV2", "TGOV3",
        "TGOV4", "TGOV5", "GAST", "GAST2A", "GASTWD", "GGOV1", "GGOV2",
        "GGOV3", "HYGOV", "HYGOV2", "HYGOV4", "HYGOVM", "HYGOVT", "WPIDHY",
        "WEHGOV", "WSHYGP", "WSHYDD", "PIDGOV", "IEESGO", "IEEEHY", "H6E",
        "CRCMGV", "DEGOV", "DEGOV1", "TGOV1N", "WT12T1", "URGS3T",
    ),
    PSS: (
        "PSS1A", "PSS2A", "PSS2B", "PSS2C", "PSS3B", "PSS4B", "PSS5", "PSS6C",
        "PSS7C", "IEEEST", "IEE2ST", "STAB1", "STAB2", "STAB3", "STAB4",
        "STBSVC", "ST2CUT", "STAB2A", "STAB3A",
    ),
}  # fmt: skip

_STD_INDEX: dict[str, str] = {m: k for k, ms in STANDARD.items() for m in ms}
_TOKEN_RX = re.compile(r"[a-z0-9]+")
#: WECC generic renewable models (``REGC_A``, ``REEC_B``, ``REPC_A``,
#: ``WT4``, ``PVD1``, ``DER_A``) named in IBR annexes.
_IBR_RX = re.compile(
    r"(?<![a-z0-9])(?:(reg|ree|rep)c[_ ]?([a-e])|(wt[34]g?[12]?|pvd1|der[_ ]?a))(?![a-z0-9])"
)
#: IEEE 421.5 short names (``ST1A``, ``AC8B``, ``DC1A``) -> ES* name.
_IEEE_SHORT = re.compile(
    r"(?<![a-z0-9])(?:tipo|type|modelo|model|ieee)\s*-?\s*((?:st|ac|dc)\d{1,2}[a-c])(?![a-z0-9])"
)

#: PowerFactory frame / DSL block titles: ``vco_RALCO``, ``avr_Unitrol``.
_FRAME_RX = re.compile(
    r"(?<![A-Za-z0-9])((?:avr|vco|exc|gov|pcu|tur|pss|pco|pmu|pmd|pcl|ppc|"
    r"wecc|reec|regc|repc|qcl|pqc)_[A-Za-z0-9][A-Za-z0-9_\-.]{0,40})"
)
#: Model named in quotes: ``el modelo “ALSEX”``, ``model "PSS2B"``.
_QUOTED_RX = re.compile(
    r"(?:model[oa]?s?|diagrama de bloques?)\s*[,:]?\s+"
    r"(?:(?!bloque)\w+\s+){0,3}?[\u201c\u201d\"\u00ab']\s*"
    r"([A-Za-z][A-Za-z0-9_\-.]{1,30})\s*[\u201c\u201d\"\u00bb']",
    re.IGNORECASE,
)
#: Unquoted custom names of the validation reports: ``el modelo
#: UNITROL_P_PSS2A``, ``(ANSALDO_RAT)``; the suffix gives the kind (names
#: without a controller suffix -- limiters, signals -- are ignored).
_NAMED_RX = re.compile(r"(?<![A-Za-z0-9_])([A-Z][A-Za-z0-9]+(?:_[A-Za-z0-9.]+)+)")
_SUFFIX_KIND = (
    (re.compile(r"_(?:rat|rav|avr|exc|vco|ex\d*)$", re.I), "exciter"),
    (re.compile(r"_(?:pss\w*|stab\w*)$", re.I), "pss"),
    (re.compile(r"_(?:tg|tv|pcu|gov|gt\d*\w*|tur\w*|egatrol)$", re.I), "governor"),
)
_FRAME_KIND = {
    "avr": EXC, "vco": EXC, "exc": EXC,
    "gov": GOV, "pcu": GOV, "tur": GOV, "pco": GOV,
    "pss": PSS,
}  # fmt: skip

#: Vendor / product tokens worth recording.
VENDORS = (
    "unitrol", "thyripol", "basler", "decs", "ex2100", "ex2000", "mark vi",
    "mark v", "mark ve", "woodward", "protech", "505e", "voith", "andritz",
    "alstom", "microrec", "abb", "siemens", "simatic", "rg3", "general electric",
    "toshiba", "mitsubishi", "hitachi", "brush", "prismic", "veo", "weg",
    "leroy", "neyrpic", "reivax", "hpc", "hydrovar", "ingeteam", "eaton",
    "caterpillar", "wartsila", "man energy", "mtu", "deif", "comap",
    "turbogas", "solar turbines", "sma", "huawei", "sungrow", "power electronics",
    "vestas", "nordex", "siemens gamesa", "goldwind", "acciona", "gamesa",
)  # fmt: skip

#: Closest-standard rules for custom models: (kind, folded-text regex, model,
#: rule name).  First match wins, so the specific rules come first.
_STRUCTURE: tuple[tuple[str, str, str, str], ...] = (
    (EXC, r"brushless|sin escobillas|diodos? rotatori|rotating diode",
     "ESAC8B", "brushless"),
    (EXC, r"excitatriz (?:de )?(?:corriente continua|cc|dc)|dc exciter|"
     r"conmutador", "IEEET1", "dc exciter"),
    (EXC, r"\bpid\b", "ESST4B", "static pid"),
    (EXC, r"\bpi\b|proporcional.?integral", "ESST4B", "static pi"),
    (EXC, r"estatic|static|tiristor|thyristor|rectificador", "ESST1A", "static"),
    (GOV, r"\A(?=.*\bpid\b)(?=.*(?:\btw\b|turbina hidr|francis|pelton|kaplan|"
     r"distribuidor|inercia del agua))", "PIDGOV", "hydro pid"),
    (GOV, r"\btw\b|inercia del agua|water (?:inertia|starting)|tubo forzado|"
     r"penstock|compuerta|distribuidor|wicket|\bgate\b", "HYGOV", "hydro"),
    (GOV, r"combustor|compresor|compressor|exhaust|gases de escape|wfnl|kturb|"
     r"temperatura de escape", "GGOV1", "gas turbine"),
    (GOV, r"recalent|reheat|alta presion|\bhp\b.*\blp\b|vapor|steam|caldera|"
     r"boiler", "IEEEG1", "steam"),
    (GOV, r"motor|diesel|engine|cilindr", "DEGOV1", "engine"),
    (PSS, r"integral of accelerating|potencia acelerante|accelerating power|"
     r"rampa|ramp.?track|\bpe\b.*\b(?:w|speed|velocidad)\b|dos entradas|"
     r"two.?input", "PSS2B", "dual input"),
    (PSS, r".", "PSS1A", "single input"),
)  # fmt: skip


@dataclass
class Evidence:
    """What one or more annex texts say about the unit's models."""

    names: dict[str, Counter[str]] = field(
        default_factory=lambda: {k: Counter() for k in KINDS}
    )
    frames: dict[str, Counter[str]] = field(
        default_factory=lambda: {k: Counter() for k in KINDS}
    )
    #: custom model names quoted in the text (``ALSEX``).
    quoted: dict[str, Counter[str]] = field(
        default_factory=lambda: {k: Counter() for k in KINDS}
    )
    vendors: Counter[str] = field(default_factory=Counter)
    #: WECC generic renewable models named (``REGC_A`` ...).
    ibr: Counter[str] = field(default_factory=Counter)
    #: kind -> folded text of the annexes that are about that kind.
    texts: dict[str, list[str]] = field(default_factory=lambda: {k: [] for k in KINDS})

    def merge(self, other: Evidence) -> None:
        """Add another annex's evidence."""
        for k in KINDS:
            self.names[k].update(other.names[k])
            self.frames[k].update(other.frames[k])
            self.quoted[k].update(other.quoted[k])
            self.texts[k].extend(other.texts[k])
        self.vendors.update(other.vendors)
        self.ibr.update(other.ibr)


def doc_kinds(doc_name: str) -> tuple[str, ...]:
    """Which controller(s) an annex is about, from its name."""
    f = fold(doc_name)
    if re.search(r"\bdpss|\bpss|estabiliz", f):
        return (PSS,)
    if re.search(r"\bdct[_ ]|\bavr\b|excita|tension|\blse[_ ]|limexc|voltage", f):
        return (EXC, PSS)
    if re.search(r"gov|velocidad|gobernador|speed|turbina|frecuencia|potencia", f):
        return (GOV,)
    return KINDS


def standard_kind(model: str) -> str | None:
    """Kind of a standard model name (``None`` when not standard)."""
    return _STD_INDEX.get(model.upper())


def analyse_text(text: str, kinds: tuple[str, ...] = KINDS) -> Evidence:
    """Evidence of one annex text, attributed to ``kinds``."""
    ev = Evidence()
    f = fold(text)
    tokens = Counter(_TOKEN_RX.findall(f))
    for tok, n in tokens.items():
        name = tok.upper()
        if name in _STD_INDEX:
            ev.names[_STD_INDEX[name]][name] += n
    for m in _IBR_RX.finditer(f):
        if m.group(1):
            ev.ibr[f"{m.group(1).upper()}C_{m.group(2).upper()}"] += 1
        else:
            ev.ibr[m.group(3).upper().replace(" ", "_")] += 1
    for m in _IEEE_SHORT.finditer(f):
        name = "ES" + m.group(1).upper()
        if name in _STD_INDEX:
            ev.names[_STD_INDEX[name]][name] += 1
    for m in _FRAME_RX.finditer(text):
        frame = m.group(1).rstrip(".-_")
        kind = _FRAME_KIND.get(frame.split("_", 1)[0].lower())
        if kind:
            ev.frames[kind][frame] += 1
    for m in _QUOTED_RX.finditer(text):
        name = m.group(1).rstrip(".-_")
        std = standard_kind(name)
        if std:
            ev.names[std][name.upper()] += 1
            continue
        fixed = _FRAME_KIND.get(name.split("_", 1)[0].lower()) or next(
            (kind for rx, kind in _SUFFIX_KIND if rx.search(name)), None
        )
        if fixed:
            ev.quoted[fixed][name] += 1
            continue
        is_pss = "pss" in name.lower() or "stab" in name.lower()
        for k in kinds:
            if (k == PSS) == is_pss:
                ev.quoted[k][name] += 1
    for m in _NAMED_RX.finditer(text):
        name = m.group(1).rstrip(".-_")
        if name.split("_", 1)[0].lower() in _FRAME_KIND:
            continue
        for rx, kind in _SUFFIX_KIND:
            if rx.search(name):
                ev.quoted[kind][name] += 1
                break
    for v in VENDORS:
        if " " not in v:
            hit = v in tokens
        else:
            hit = bool(re.search(r"(?<![a-z0-9])" + re.escape(v) + r"(?![a-z0-9])", f))
        if hit:
            ev.vendors[v] += 1
    for k in kinds:
        ev.texts[k].append(f)
    return ev


@dataclass
class Guess:
    """A model found (or proposed) for one controller of a unit."""

    model: str = ""
    standard: str = ""
    how: str = ""

    @property
    def found(self) -> bool:
        """True when a model name or a structural proposal exists."""
        return bool(self.model or self.standard)


def _frame_standard(frame: str) -> str:
    """Standard model hidden in a frame title (``avr_ESST1A`` -> ESST1A)."""
    tail = frame.split("_", 1)[-1].upper().replace("-", "").replace(".", "")
    for m in sorted(_STD_INDEX, key=len, reverse=True):
        if tail.startswith(m):
            return m
    return ""


def closest(kind: str, text: str) -> tuple[str, str]:
    """``(closest standard model, rule)`` of a custom model's text."""
    for k, rx, model, rule in _STRUCTURE:
        if k == kind and re.search(rx, text, re.S):
            return model, rule
    return "", ""


def guess(ev: Evidence, kind: str) -> Guess:
    """Best model of one kind: a frame (custom or built-in), else a
    standard name in the text, else nothing.  A custom frame gets the
    closest standard model from the structure rules."""
    frames = ev.frames[kind]
    names = ev.names[kind]
    quoted = ev.quoted[kind]
    alias = f" [{quoted.most_common(1)[0][0]}]" if quoted else ""
    if frames:
        frame = frames.most_common(1)[0][0] + alias
        std = _frame_standard(frame)
        if std and standard_kind(std) == kind:
            return Guess(frame, std, "frame: standard")
        if names:
            return Guess(frame, names.most_common(1)[0][0], "frame + named in text")
        model, rule = closest(kind, " ".join(ev.texts[kind]))
        return Guess(
            frame,
            model,
            f"frame: custom, closest by {rule}" if model else "frame: custom",
        )
    if names:
        name = names.most_common(1)[0][0]
        return Guess(name, name, "named in text")
    if quoted:
        model, rule = closest(kind, " ".join(ev.texts[kind]))
        how = f"quoted custom, closest by {rule}" if model else "quoted custom"
        return Guess(quoted.most_common(1)[0][0], model, how)
    return Guess()


def technology_governor(
    technology: str, gov_type: str = "", unit_name: str = "", text: str = ""
) -> tuple[str, str]:
    """``(standard governor, rule)`` of a unit from the prime mover: the
    technology (and the ``-TG`` / ``-TV`` of a combined-cycle unit name),
    refined by a PID controller (hydro PID -> PIDGOV) declared in the
    sheet or met in the annex text.  The governor family follows the
    prime mover, so a custom governor frame gets its closest standard
    model from here, not from keywords."""
    t, g, n = fold(technology), fold(gov_type), fold(unit_name)
    if "hidro" in t:
        if re.search(r"\bpid\b", g) or re.search(r"\bpid\b", text):
            return "PIDGOV", "hydro PID"
        return "HYGOV", "hydro"
    if "motor" in t:
        return "DEGOV1", "engine"
    if re.search(r"\btg\d*\b|\bgt\b", n) or re.search(r"\btg\b|gas", t):
        return "GGOV1", "gas turbine"
    if re.search(r"\btv\b|vapor|geot|termosolar|cogeneraci", t) or re.search(
        r"\btv\d*\b", n
    ):
        return "IEEEG1", "steam turbine"
    if "cc" in t:
        return "GGOV1", "gas turbine"
    return "", ""
