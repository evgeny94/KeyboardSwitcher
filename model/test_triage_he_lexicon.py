"""Regression test: everyday Hebrew words and geresh/gershayim words are
attested in the Hebrew triage lexicon.

Gap (2026-12-17): the lexicon lacked words like "בסדר", "חחח", "וואטסאפ",
and the build dropped every word containing ' or ".  In the app the
geresh survives only when typed on the English layout (W key -> "'"); on the
Hebrew layout both marks are stripped (cpp/src/main.cpp keeps letters and
spaces only), so both forms must be attested.

Run:  python model/build_triage_artifacts.py   (once, writes triage_data/)
      python model/test_triage_he_lexicon.py
"""
import sys

from triage import LexicalTriage, TriageParams


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    t = LexicalTriage(params=TriageParams(w_fuzzy=0, w_trigram=0, w_lsh=0),
                      enable_fuzzy=False, enable_lsh=False)
    cases = [
        # (text, why)
        ("בסדר", "everyday word from hebrew_supplement"),
        ("חחח", "laughter"),
        ("וואטסאפ", "brand"),
        ("קומיט", "tech loanword"),
        ("צ'יפס", "geresh kept: typed on the English layout"),
        ("ציפס", "geresh stripped: typed on the Hebrew layout"),
        ("צהל", "gershayim stripped: the only form the app passes"),
        ("וכו'", "trailing geresh kept"),
        ("הכל בסדר", "phrase from test_phrases_lite"),
    ]
    failed = 0
    for text, why in cases:
        got = t.evidence(text, "he")
        ok = got == 1.0
        failed += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {text!r:>14} ev={got:.3f}  {why}")
    # Gershayim forms are never emitted: '"' never reaches the triage.
    if 'צה"ל' in t._sets["he"]:
        failed += 1
        print("FAIL gershayim form 'צה\"ל' must not be in the lexicon")
    print(f"{len(cases) + 1 - failed}/{len(cases) + 1} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
