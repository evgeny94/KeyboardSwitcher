#!/usr/bin/env python3
"""Measure a proposed "target-lexicon veto" for short switches INTO Hebrew.

Run:  python -I measure_he_lexicon_veto.py --sample 200          (static + real harness)
      python -I measure_he_lexicon_veto.py --static-only         (no ONNX, seconds)

Veto under test: when a switch targets Hebrew and the converted text has
<= T letters, block it unless the Hebrew text is lexically plausible.
  strict: every complete word is in lexicon_he and the last (partial) word is
          a prefix of a lexicon word (text ending in a space = all complete).
  loose : block only if NO word is attested (complete word in lexicon, or last
          partial word of >= 2 letters that is a lexicon prefix).
Final forms are normalised (ך→כ ם→מ ן→נ ף→פ ץ→צ), as in triage.py.

Parts:
  1. the 9 real en->he false switches from feedback.jsonl (static check)
  2. static TP loss on Hebrew samples, per incremental prefix (>= 3 letters,
     the ->he EarlyDetectionMinChars), incl. a trailing-space prefix
  3. real harness (evaluate_transitions + test_phrases_lite, triage on) with
     the veto injected through a wrapper triage object (no harness edits).
"""
from __future__ import annotations

import argparse
import bisect
import ctypes
import os
import sys
import time

sys.stdout.reconfigure(encoding="utf-8")
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

from triage import HEBREW_FINALS  # single source for the finals map

LEX_PATH = os.path.join(SCRIPT_DIR, "triage_data", "lexicon_he.txt")
THRESHOLDS = (4, 5, 6)
VARIANTS = ("strict", "loose")
HE_MIN_FIRE_CHARS = 3  # EarlyDetectionMinChars for en->he / ru->he (chars incl. spaces)

# Real false switches (owner's feedback log), converted Hebrew text as the
# app produced it.  original -> converted.
FALSE_SWITCHES = [
    ("yyyy", "טטטט"), ("ynal", "טמשך"), ("ytf n", "טאכ מ"), ("yrea", "טרקש"),
    ("ybe ", "טנק "), ("yf ryno", "טכ רטמם"), ("msft", "צדכא"), ("טpl", "טפך"),
    ("ש1 a1 tp", "ש1 ש1 אפ"),
]

# Hand-picked everyday Hebrew (chat words, slang, loanwords, names,
# abbreviations).  NOT frequency-ranked: no Hebrew frequency list exists in
# the repo.  Order is a rough guess of how common each is in chat.
COMMON_HE = """
כן לא מה למה איך אבל גם רק עוד כבר אז טוב יופי נו די אני אתה את הוא היא
אנחנו הם זה זאת יש אין של על עם אם כי או עד אחרי לפני היום מחר אתמול עכשיו
בסדר וואלה סבבה אחלה יאללה תודה אוקיי אוקי ביי היי הי חח חחח חחחח לול וואו
אה אהה אממ אמ מגניב ממש בדיוק נכון סתם פשוט בטח אולי אחי אחותי מאמי נשמה
חבר חברה בית עבודה שלום בוקר ערב לילה שבוע שנה רגע שניה דקה שעה
מעולה מושלם יפה בכיף בשמחה תותח חמוד באסה חבל לגמרי ממש סבבה בדוק
ברור כמובן אגב בעצם כאילו יעני אחשלי יאפ נייס סורי פליז אוקיי
אפליקציה מייל טלפון פלאפון אינטרנט וואטסאפ ווטסאפ פייסבוק גוגל אינסטגרם
טיקטוק יוטיוב זום מחשב לפטופ קוד באג פיצר ריפו קומיט דיפלוי סרבר
פרונט בקאנד דאטה מודל לינק קישור קובץ תיקייה סיסמה משתמש
דני יוסי משה נועה מיכל אבי רוני שירה תמר עומר איתי יעל
תל אביב ירושלים חיפה באר שבע אילת רמת גן
""".split()
COMMON_HE_PHRASES = [
    "בסדר גמור", "הכל בסדר", "מה קורה", "מה נשמע", "מה המצב", "וואלה סבבה",
    "אין בעיה", "יאללה ביי", "תודה רבה", "סבבה אחי", "כן כן", "לא לא",
    "אני בדרך", "עוד רגע", "רגע אחד", "נדבר אחר כך", "אחלה תודה",
    "צ'יפס", "ת\"א", "בע\"מ", "צה\"ל", "וכו'", "עו\"ד", "ש\"ח", "ג'ינס",
]


# ------------------------------------------------------------------ lexicon
class HeLexicon:
    def __init__(self, path: str = LEX_PATH) -> None:
        with open(path, encoding="utf-8") as f:
            words = [w.strip().translate(HEBREW_FINALS) for w in f if w.strip()]
        self.set = set(words)
        self.sorted = sorted(self.set)

    def has(self, w: str) -> bool:
        return w in self.set

    def is_prefix(self, p: str) -> bool:
        i = bisect.bisect_left(self.sorted, p)
        return i < len(self.sorted) and self.sorted[i].startswith(p)


def he_letters(text: str) -> int:
    return sum(1 for c in text if "א" <= c <= "ת")


def _split(text: str):
    """-> (complete words, last partial word or '')."""
    norm = text.translate(HEBREW_FINALS)
    toks = [t for t in norm.split(" ") if t]
    if not toks:
        return [], ""
    if norm.endswith(" "):
        return toks, ""
    return toks[:-1], toks[-1]


def plausible(lex: HeLexicon, text: str, variant: str) -> bool:
    complete, last = _split(text)
    if variant == "strict":
        if not all(lex.has(w) for w in complete):
            return False
        return (not last) or lex.is_prefix(last)
    # loose: any attested word
    if any(lex.has(w) for w in complete):
        return True
    return len(last) >= 2 and lex.is_prefix(last)


def vetoed(lex: HeLexicon, he_text: str, thr: int, variant: str) -> bool:
    return he_letters(he_text) <= thr and not plausible(lex, he_text, variant)


# ------------------------------------------------------------ static parts
def fire_prefixes(he: str):
    """Every prefix the incremental detector could fire on (>= 3 chars, as the
    harness counts n incl. spaces/punctuation), plus the text followed by a
    space (the app keeps buffering across it)."""
    full = he if he.endswith(" ") else he + " "
    return [full[:n] for n in range(HE_MIN_FIRE_CHARS, len(full) + 1)]


def static_loss(lex, items, thr, variant):
    first = allp = 0
    lost_all, lost_first = [], []
    for he in items:
        pref = fire_prefixes(he)
        if not pref:
            continue
        b = [vetoed(lex, p, thr, variant) for p in pref]
        if b[0]:
            first += 1
            lost_first.append(he)
        if all(b):
            allp += 1
            lost_all.append(he)
    n = sum(1 for he in items if fire_prefixes(he))
    return n, first, allp, lost_first, lost_all


def _curated():
    """CURATED from test_phrases_lite without importing it (that import needs
    onnxruntime); parsed, not copied, so the list has one source."""
    import ast
    src = open(os.path.join(SCRIPT_DIR, "test_phrases_lite.py"), encoding="utf-8").read()
    for node in ast.parse(src).body:
        if isinstance(node, ast.Assign) and getattr(node.targets[0], "id", "") == "CURATED":
            return ast.literal_eval(node.value)
    raise RuntimeError("CURATED not found in test_phrases_lite.py")


def run_static(lex, sample, seed):
    import random
    print("=" * 72)
    print("1. Real false switches (en->he) blocked by the veto")
    print("=" * 72)
    for thr in THRESHOLDS:
        for var in VARIANTS:
            blocked = [o for o, he in FALSE_SWITCHES if vetoed(lex, he, thr, var)]
            missed = [f"{o}->{he}" for o, he in FALSE_SWITCHES
                      if not vetoed(lex, he, thr, var)]
            print(f"  T<={thr} {var:<6}: {len(blocked)}/9 blocked; "
                  f"not blocked: {missed}")
    print("  per item (letters, strict-plausible, loose-plausible):")
    for o, he in FALSE_SWITCHES:
        print(f"    {o!r:>12} -> {he!r:<12} L={he_letters(he)} "
              f"strict={plausible(lex, he, 'strict')} loose={plausible(lex, he, 'loose')}")
    # A false switch is only fixed if EVERY earlier prefix it could have
    # fired on (>= 3 letters) is blocked too.
    print("  blocked at ALL fire-able prefixes (>= 3 chars) of the logged text:")
    for thr in THRESHOLDS:
        for var in VARIANTS:
            ok = [o for o, he in FALSE_SWITCHES
                  if all(vetoed(lex, he[:n], thr, var)
                         for n in range(HE_MIN_FIRE_CHARS, len(he) + 1))]
            print(f"    T<={thr} {var:<6}: {len(ok)}/9")

    # Hebrew TP samples
    vocab_path = os.path.join(SCRIPT_DIR, "vocabulary", "hebrew_vocabulary")
    with open(vocab_path, encoding="utf-8") as f:
        vocab = [w.strip() for w in f if 2 <= len(w.strip()) <= 12 and w.strip().isalpha()]
    vs = random.Random(seed).sample(vocab, min(sample, len(vocab)))
    in_lex = sum(1 for w in vs if lex.has(w.translate(HEBREW_FINALS)))
    curated = [p for p, l in _curated() if l == "he"]
    common = list(dict.fromkeys(COMMON_HE)) + COMMON_HE_PHRASES

    print()
    print("=" * 72)
    print("2. Static Hebrew TP loss (prefixes >= 3 chars + trailing space)")
    print("=" * 72)
    print(f"  NOTE: harness vocab sample: {in_lex}/{len(vs)} words are in the "
          f"lexicon (same source list) -> vocab loss is ~0 by construction.")
    sets = [("vocab sample (harness, seed %d)" % seed, vs),
            ("curated phrases (test_phrases_lite)", curated),
            ("hand list: everyday words/slang/names/abbr.", common)]
    for name, items in sets:
        print(f"\n  {name}:")
        for thr in THRESHOLDS:
            for var in VARIANTS:
                n, f1, fa, lf, la = static_loss(lex, items, thr, var)
                print(f"    T<={thr} {var:<6}: blocked at first fire {f1}/{n} "
                      f"({f1/n:.1%}), at ALL prefixes {fa}/{n} ({fa/n:.1%})")
                if name.startswith("hand") or name.startswith("curated"):
                    if la:
                        print(f"        never fires: {la}")
                    extra = [x for x in lf if x not in la]
                    if extra:
                        print(f"        delayed only: {extra}")
    missing = [w for w in common if " " not in w
               and not lex.has(w.translate(HEBREW_FINALS))]
    print(f"\n  hand-list words NOT in lexicon ({len(missing)}): {missing}")


# ------------------------------------------------------------ real harness
_PyFrame_LocalsToFast = ctypes.pythonapi.PyFrame_LocalsToFast
_PyFrame_LocalsToFast.argtypes = [ctypes.py_object, ctypes.c_int]


class VetoTriage:
    """Wraps the real LexicalTriage.  Both harnesses call
    triage.evidence(variants[0], current_lang) right after deciding
    best_lang/best_variant; at that point we apply the veto by rewriting the
    caller's best_lang to current_lang (= "stay", no switch, streak resets)."""

    def __init__(self, real, lex, thr, variant):
        self.real, self.lex, self.thr, self.variant = real, lex, thr, variant
        self.params = real.params
        self.events = 0
        self.blocked_texts = set()

    def evidence(self, text, lang):
        fr = sys._getframe(1)
        loc = fr.f_locals
        best_lang, cur = loc.get("best_lang"), loc.get("current_lang")
        if (best_lang == "he" and cur != "he" and lang == cur
                and text == loc.get("variants", [None])[0]):
            bv = loc.get("best_variant", "")
            if vetoed(self.lex, bv, self.thr, self.variant):
                self.events += 1
                self.blocked_texts.add(bv)
                loc["best_lang"] = cur
                _PyFrame_LocalsToFast(fr, 0)
                return 0.0
        return self.real.evidence(text, lang)


def run_harness(lex, sample, seed, max_len):
    import functools
    import Languages
    import evaluate_transitions as ET
    import test_phrases_lite as TPL
    from triage import LexicalTriage

    print("\n" + "=" * 72)
    print(f"3. Real harness, triage on, sample={sample} seed={seed}")
    print("=" * 72)
    t0 = time.perf_counter()
    model_args = Languages.load_model()
    raw = Languages.predict_language_with_confidence

    @functools.lru_cache(maxsize=None)
    def cached(text):
        return raw(text, *model_args)

    def pred(text, *_a):
        return cached(text)

    ET.predict_language_with_confidence = pred   # cache across runs only
    TPL.predict_language_with_confidence = pred
    real = LexicalTriage()
    words = {l: ET.load_vocab(l, sample, seed, 2, max_len) for l in ET.LANGS}
    pairs = [("en", "he"), ("ru", "he")]

    def per_word(tri):
        """-> {pair: (tp_set, fp_set)} of words that switched to he."""
        out = {}
        for f, t in pairs:
            tp = set()
            for w in words[t]:
                r = ET.evaluate_pair({t: [w], f: []}, f, t, model_args, triage=tri)
                if r[0]:
                    tp.add(w)
            fp = set()
            for w in words[f]:
                r = ET.evaluate_pair({t: [], f: [w]}, f, t, model_args, triage=tri)
                if r[2]:
                    fp.add(w)
            out[(f, t)] = (tp, fp)
        return out

    def phrases(tri):
        hits = set()
        for native, lang in TPL.CURATED:
            if lang != "he":
                continue
            for src in ("en", "ru"):
                m = Languages.convert_text_bidirectional(
                    native, TPL.LAYOUTS["he"], TPL.LAYOUTS[src])
                if TPL.predict(m, src, model_args, True, triage=tri) == "he":
                    hits.add((native, src))
        return hits

    base = per_word(real)
    base_ph = phrases(real)
    print(f"  baseline (triage on): " + ", ".join(
        f"{f}->{t} TP {len(b[0])}/{len(words[t])} FP {len(b[1])}/{len(words[f])}"
        for (f, t), b in base.items()) + f", he phrases {len(base_ph)}/80")
    for thr in THRESHOLDS:
        for var in VARIANTS:
            vt = VetoTriage(real, lex, thr, var)
            res = per_word(vt)
            ph = phrases(vt)
            parts = []
            lost_all = []
            for pr in pairs:
                (btp, bfp), (vtp, vfp) = base[pr], res[pr]
                parts.append(f"{pr[0]}->{pr[1]} dTP {len(vtp)-len(btp):+d} "
                             f"dFP {len(vfp)-len(bfp):+d}")
                lost_all += sorted(btp - vtp)
            print(f"  T<={thr} {var:<6}: " + "; ".join(parts)
                  + f"; he phrases {len(ph)}/80 ({len(ph)-len(base_ph):+d})"
                  + f"; veto events {vt.events}")
            if lost_all:
                print(f"      lost TP words: {lost_all[:40]}")
            if base_ph - ph:
                print(f"      lost phrases: {sorted(base_ph - ph)}")
    print(f"  harness time {time.perf_counter() - t0:.0f}s")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--sample", type=int, default=200)
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--max-len", type=int, default=12)
    ap.add_argument("--static-only", action="store_true")
    a = ap.parse_args()
    lex = HeLexicon()
    run_static(lex, a.sample, a.seed)
    if not a.static_only:
        run_harness(lex, a.sample, a.seed, a.max_len)
    return 0


if __name__ == "__main__":
    sys.exit(main())
