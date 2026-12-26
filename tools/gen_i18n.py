#!/usr/bin/env python3
"""Generate the wallet i18n tables from i18n/*.json.

Source of truth: i18n/en.json (key order there = enum order in i18n_keys.h).
With --strict each locale file must carry exactly the same key set. Without
it (the default until the first official release) a missing or reshaped line,
or a whole missing locale file, falls back to English with a warning.

Emits (all marked GENERATED, never hand-edit):
  main/i18n_keys.h        enum STR_<KEY> ... STR_N
  main/i18n_tables.c      one const table per locale + the locale index
  tools/fonts/glyphs_{ja,ko,zh}.txt  sorted non-ASCII codepoints per CJK font
                            class, consumed by tools/fonts/gen_fonts.sh (M2).
                            There is deliberately no glyphs_lat.txt: see the
                            note beside the emitter below.

Hard checks (exit 1): key-set mismatch, printf-specifier sequence mismatch
vs English (lv_vsnprintf has no positional args, so order is law), em/en
dashes (house style). Soft: warns when a translation is >40% longer than
the English (overflow risk on fixed 800x480 layouts).
"""
import json
import os
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# THE locale manifest: adding a language = one i18n/<stem>.json + one row
# here (at the END). The generator emits the enum (i18n_keys.h), the metadata
# + picker-order tables (i18n_tables.c), and the font glyph lists from this
# list alone - nothing else to keep in sync.
#
# enum order = firmware order = NVS "lang" values. APPEND ONLY: inserting a
# language re-numbers everything after it and breaks stored NVS settings
# (FROZEN_NVS below hard-fails the build if a shipped position moves).
LOCALES = [
    # (file stem, C identifier, font class, native picker name)
    ("en", "en", "lat", "ENGLISH"),
    ("de", "de", "lat", "DEUTSCH"),
    ("es-MX", "es", "lat", "ESPAÑOL (MÉXICO)"),
    ("fr", "fr", "lat", "FRANÇAIS"),
    ("it", "it", "lat", "ITALIANO"),
    ("ja", "ja", "ja", "日本語"),
    ("ko", "ko", "ko", "한국어"),
    ("nl", "nl", "lat", "NEDERLANDS"),
    ("pl", "pl", "lat", "POLSKI"),
    ("pt-BR", "pt", "lat", "PORTUGUÊS (BRASIL)"),
    ("ru", "ru", "lat", "РУССКИЙ"),
    ("tr", "tr", "lat", "TÜRKÇE"),
    ("vi", "vi", "lat", "TIẾNG VIỆT"),
    ("zh-CN", "zh", "zh", "中文"),
    ("es-ES", "es_es", "lat", "ESPAÑOL (ESPAÑA)"),
    ("pt-PT", "pt_pt", "lat", "PORTUGUÊS (PORTUGAL)"),
]

# Every locale that has shipped in a release, frozen at its NVS value. A
# mismatch against LOCALES means someone reordered/inserted/removed a row -
# which would silently switch the language on every deployed device. New
# locales: append to LOCALES, ship, then freeze them here.
FROZEN_NVS = {
    "en": 0, "de": 1, "es-MX": 2, "fr": 3, "it": 4, "ja": 5, "ko": 6,
    "nl": 7, "pl": 8, "pt-BR": 9, "ru": 10, "tr": 11, "vi": 12, "zh-CN": 13,
    "es-ES": 14, "pt-PT": 15,
}

# Languages taken out on 2026-12-02 (nobody asked for them; each can come back
# when someone does, from i18n/retired/). Devices that shipped with one of them
# saved its number, which now reads past the end and shows English. These
# numbers stay theirs: a language put back takes its own old number, and no
# other language may take one, or a device that saved Czech would wake up in
# whatever language took 19.
RETIRED_NVS = {
    "nb-NO": 16, "sv-SE": 17, "da-DK": 18, "cs-CZ": 19, "hr-HR": 20,
    "hu-HU": 21, "ms-MY": 22,
}

# Must match LAT_RANGES in tools/fonts/gen_fonts.sh. A character outside the
# generated font is not a cosmetic problem: LVGL 9.5 hard-hangs rendering a
# label whose glyphs are all missing (line breaking never advances), so this
# check is a hard FAIL, on the sim and the device alike.
LAT_RANGES = [
    (0x20, 0x7E), (0xA0, 0xFF), (0x100, 0x17F), (0x1A0, 0x1B0),
    (0x1EA0, 0x1EF9), (0x400, 0x45F), (0x490, 0x491),
    (0x2018, 0x201D), (0x2022, 0x2022), (0x2026, 0x2026),
]


def lat_covered(ch):
    cp = ord(ch)
    return any(a <= cp <= b for a, b in LAT_RANGES)

SPEC_RE = re.compile(r"%(?:[-+ #0]*[0-9.]*(?:hh|h|ll|l|j|z|t|L)?[diuoxXeEfFgGaAcsp]|%)")

# A coordinator's BRAND on the glass, and the only two keys allowed to carry
# one. The pairing screen offers a choice between two apps and names both,
# which is the one screen where a brand is the answer to the question being
# asked. Anywhere else it is a guess: the pick is a file-static reset on entry,
# so no screen outside pairing knows which coordinator an owner runs, and four
# signing strings told a BlueWallet owner to open Sparrow -- "open in Sparrow",
# the QR and SD handoff captions, and the empty card lane. They say "your
# coordinator" now, which is the word the rest of the product uses and the one
# the readme's table defines.
#
# EVERY LOCALE, not English alone. Those four were translated into twenty
# languages with the brand carried through untouched, so a rule reading
# i18n/en.json would have reported the glass clean while twenty locales still
# named one app. A third coordinator joins this list the day anything names it.
APP_NAME_OK = {"I_APP_DESKTOP", "I_APP_MOBILE"}
APP_NAME_RE = re.compile(r"Sparrow|BlueWallet")

GEN_HDR = "// GENERATED by tools/gen_i18n.py - do not hand-edit\n"


def c_escape(s: str) -> str:
    out = []
    for ch in s:
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\t":
            out.append("\\t")
        else:
            out.append(ch)  # raw UTF-8: LV_TXT_ENC_UTF8 on both builds
    return "".join(out)


def load(stem):
    p = ROOT / "i18n" / f"{stem}.json"
    if not p.exists():
        return None
    with open(p, encoding="utf-8") as f:
        return json.load(f)


def pick_order():
    """Picker display order: alphabetical with variants adjacent (diacritics
    folded for sorting), Cyrillic after Latin, CJK last in enum order."""
    import unicodedata

    def key(i):
        native = LOCALES[i][3]
        cp = ord(native[0])
        bucket = 0 if cp < 0x370 else 1 if cp <= 0x4FF else 2
        folded = "".join(ch for ch in unicodedata.normalize("NFD", native)
                         if not unicodedata.combining(ch))
        return (bucket, folded if bucket < 2 else "", i)

    return sorted(range(len(LOCALES)), key=key)


# Keys that are legitimately the same in every language, so the untranslated
# check below must not flag them. Proper nouns and the Bitcoin address type
# names other wallets print in English too. Anything added here needs a reason
# on its line; "we did not get round to it" is not one.
UNTRANSLATED_OK = {
    # "OK" is the word in every language still shipped; only Croatian, retired
    # on 2026-12-02, had its own.
    "C_OK",
    # The two smartcard applets: product names, the same in every locale.
    "CD_SATO_ROW",
    "CD_SK_ROW",
    # The YubiKey way in. Born under the English-only rule; English in the
    # other locales until the owner has seen the English on the device.
    "YK_ROW",
    "YK_ROW_SUB",
    "YK_PLUG_S",
    "YK_BACKUP_BTN",
    "YK_TAP_T",
    "YK_TAP_S",
    "YK_SET_T",
    "YK_YOURS_T",
    "YK_YOURS_B",
    "YK_REPLACE",
    "YK_TURN_OFF",
    "YK_NOT_YOURS_B",
    "YK_FAIL_T",
    "YK_E_NOT_FIDO",
    "YK_E_PIN",
    "YK_E_OLD",
    "YK_E_TOUCH",
    "YK_E_GONE",
    "YK_E_OTHER",
    "YK_SET_TAP_B",
    "YK_F_KEEP_C",
    "YK_F_KEEP_V",
    "YK_F_LOST_C",
    "YK_F_LOST_V",
    # The way in by the owner's own word: the WAYS IN row and page, the word
    # screens' refusals and save, and the update notice. Born under the
    # English-only rule; English in the other locales until the owner has
    # seen the English on the device.
    "WI_ROW",
    "WI_ROW_SUB",
    "WI_WORD_T",
    "WI_WORD_TAP_V",
    "WI_NEW_WORD",
    "WI_NEW_PASS",
    "WI_REF_KISS",
    "WI_REF_LONG",
    "WI_REF_TAP",
    "WI_SAVE_T",
    "WI_C1_H",
    "WI_C1_B",
    "WI_C2_B",
    "WI_HOLD",
    "WI_DONE_T",
    "WI_OPEN_H",
    "WI_OPEN_V",
    "WI_NOTE_T",
    "WI_NOTE_TAP_B",
    # A silent payment paid together with another signer: its refusals,
    # the caution rows and their explanations, and the share only pass's
    # title, slide and next step lines. Born under the English-only rule;
    # English in the other locales until the translation sweep.
    "S_C_SHARED",
    "S_C_SHARE_ONLY",
    "S_WHY_SHARED",
    "S_WHY_SHARE_ONLY",
    "S_SHARE_T",
    "S_SHARING",
    "S_HOLD_TO_SHARE",
    "S_QR_SUB_SHARE",
    "S_SD_NEXT_SHARE",
    "P_SP_SHARE_BAD",
    "P_SP_SHARED_INPUTS",
    "S_D_FOREIGN_IN",
    # BIP68 relative lock: the badge, its units and the card line. Born
    # under the English-only rule; English in the other locales until the
    # translation sweep.
    "S_RLOCK_BADGE_FMT",
    "P_RELLOCK",
    # An input that arrives finished, and one in a shared send with no
    # derivation that fits it. Born under the English-only rule.
    "P_IN_FINAL",
    "P_IN_NO_PATH",
    "S_RLOCK_BLOCKS_FMT",
    "S_RLOCK_MIN_FMT",
    "S_RLOCK_HOURS_FMT",
    "S_RLOCK_DAYS_FMT",
    "S_D_RLOCK_FMT",
    # An absolute lock set as a time, its card and caption, and the card for
    # a lock no input enforces. Born under the English-only rule; English in
    # the other locales until the translation sweep.
    "S_LOCK_DATE_FMT",
    "S_D_LT_TIME",
    "S_D_LT_OFF",
    "S_D_LT_TIME_CAP",
    # New device radio explainer; English in other locales until the UI
    # translation sweep, matching the other new Settings help cards.
    "I_DEV_RADIO_HELP",
    # What the post-setup screen says about a backup a RESTORE just
    # proved, in place of the flat red "not verified" it used to show at
    # the end of the one flow that had demonstrated a working backup.
    # Born under the English-only rule; English in the other twenty
    # until the sweep.
    "L_BACKUP_KEF_OPENED", "L_BACKUP_WORDS_USED",
    # The erase gate's return leg. Its predecessor said ONCE MORE, which
    # read as "repeat the stroke" over a knob already at the far end; this
    # one names the direction instead. Born under the English-only rule;
    # English in the other twenty until the sweep.
    "G_HOLD_WIPE_BACK",
    # The band's unread count, and the second page a term card can have. Born
    # under the English-only rule; English in the other twenty until the sweep.
    "H_UNREAD_FMT", "H_MORE", "T_FEE2_HEAD", "T_FEE2_C1", "T_FEE2_C2",
    "T_FEE2_C3", "T_FEE2_B", "T_FEE2_VB", "T_FEE2_SPV",
    "T_WATCH_P2_HEAD", "T_WATCH_P2_B",
    # The second first-run hint, for the row that grows. Born under the
    # English-only rule; English in the other twenty until the sweep.
    "H_HINT_ROW",
    # The SETTINGS row that opens all ten term cards, and its screen. Born
    # under the English-only rule; English in the other twenty until the sweep.
    "I_ROW_TERMS", "I_ROW_TERMS_SUB", "I_TERMS_UNREAD_FMT",
    "I_TERMS_ALL_READ", "I_TERMS_T",
    # The ten term cards. Born under the English-only rule; English in the
    # other twenty until the sweep.
    "T_SEED_CAP", "T_SEED_VAL", "T_SEED_PLAIN",
    "T_PASS_CAP", "T_PASS_VAL", "T_PASS_PLAIN",
    "T_FP_CAP", "T_FP_VAL", "T_FP_PLAIN", "T_FP_TERM",
    "T_WATCH_CAP", "T_WATCH_VAL", "T_WATCH_PLAIN", "T_WATCH_TERM",
    "T_PATH_CAP", "T_PATH_VAL", "T_PATH_PLAIN",
    "T_RNG_CAP", "T_RNG_VAL", "T_RNG_PLAIN", "T_RNG_TERM",
    "T_DECOY_CAP", "T_DECOY_VAL", "T_DECOY_PLAIN", "T_DECOY_TERM",
    "T_KEY_CAP", "T_KEY_VAL", "T_KEY_PLAIN", "T_KEY_TERM",
    # The locked backup screen, moved onto the explainer shape. Born under the
    # English-only rule; English in the other twenty until the sweep.
    "I_KEF_HEAD", "I_KEF_EXP_B", "I_KEF_EXP_B_NP", "I_KEF_F1_C",
    "I_KEF_F1_V", "I_KEF_F1_C_NP", "I_KEF_F1_V_NP", "I_KEF_TERM",
    # What the sign screen says about a refusal it can actually answer: the
    # ownership mismatch and the wrong network. Born under the English-only
    # rule; English in the other twenty until the sweep.
    "S_STOP_ASKS", "S_STOP_FP_B", "S_STOP_NOFP_B", "S_STOP_NET_B",
    # The claim each of the two sparse SIGN explainers was missing: what
    # sighash ALL buys you, and what a merge hands out. Born under the
    # English-only rule; English in the other twenty until the sweep.
    "S_D_SH_CAP", "S_D_SH_VAL", "S_WHY_MERGE_CAP", "S_WHY_MERGE_VAL",
    # What a pass on the randomness audit LOOKS like, said in a line -- the
    # page taught the method and the caveat and never the good outcome. Born
    # under the English-only rule; English in the other twenty until the sweep.
    "W_RNG_FAIR_H", "W_RNG_FAIR_B",
    # The SIGNED screen's own row: the subtitle and the file caption. Born
    # under the English-only rule; English in the other twenty until the sweep.
    # S_OUTS_FIXED and the three S_STEP_* went with the chip and the numbered
    # strip they labelled -- deleted rather than left translated, because a key
    # nothing draws is paid for in twenty one locales for ever.
    "S_DONE_SUB2", "S_FILE_CAP",
    # What the SD screen says to do next, in place of that strip. Born under
    # the English-only rule; English in the other twenty until the sweep.
    "S_SD_NEXT",
    # ...and the arrival motion's own two lines: what the device did with the
    # bytes, on each of the two channels, and the sentence naming the code.
    # S_MOTION_CAP was here and is gone -- the ribbon has no caption row, and
    # a key nothing references is paid for in twenty one locales for ever
    # (tools/check_i18n_orphans.py). Born under the English-only rule; English
    # in the other twenty until the sweep.
    "S_MO_WRITING_SD", "S_MO_WRITING_QR", "S_MO_WRITTEN_SD",
    "S_MO_WRITTEN_QR", "S_MO_SENT",
    # The block a locked transaction has to wait for -- the badge on the sign
    # title line, and the caption on the card it opens. Born under the
    # English-only rule; English in the other twenty until the sweep.
    "S_LOCK_AFTER_FMT", "S_D_LT_CAP",
    # The share of the payment that made a fee "high", said on the caution that
    # says it. Born under the English-only rule; English in the other twenty
    # until the sweep.
    "S_C_HIGHFEE_PCT",
    # The word over the input side's total, which was a bare figure floating
    # between the caption and the graph. Born under the English-only rule;
    # English in the other twenty until the sweep.
    "S_IN_TOTAL",
    # Where to put the file when a card holds none this device can read, and
    # what REMOVE FILES costs before the slide. Born under the English-only
    # rule; English in the other twenty until the sweep.
    "S_FIX_SD", "S_RM_PERMANENT",
    # What a refusal with no remedy says instead of 258px of nothing:
    # no signature was made, and the coordinator builds it again. Born
    # under the English-only rule; English in the other twenty until the
    # sweep.
    "S_STOP_NOSIG", "S_STOP_REDO",
    # The SIGN term cards. Born under the English-only rule; English in the
    # other twenty until the sweep.
    "T_PSBT_CAP", "T_PSBT_VAL", "T_PSBT_PLAIN", "T_PSBT_TERM",
    "T_FEE_CAP", "T_FEE_VAL", "T_FEE_PLAIN", "T_FEE_TERM",
    "T_CHANGE_CAP", "T_CHANGE_VAL", "T_CHANGE_PLAIN", "T_CHANGE_TERM",
    "I_APP_DESKTOP",   # Sparrow, a product name
    "I_APP_MOBILE",    # BlueWallet, a product name
    # The BlueWallet import PATH, and it is the app's own menu in the app's own
    # words: an owner reads it off this screen and looks for those words on
    # their phone, so translating it would send them hunting for a menu that
    # does not exist. Its second line was a sentence about "watch only" meaning
    # the import worked, which the standing line on the same screen already
    # says -- and no signer worth copying explains it on the device at all;
    # Jade's whole QR export UI is short labels and nothing else.
    "I_NOTE_BW",
    "S_TY_LEGACY",     # Legacy / Nested SegWit / Native SegWit: the address type
    "S_TY_NESTED",     # names as every coordinator and the BIPs spell them, and
    "S_TY_NATIVE",     # the string a user matches against another wallet's UI
    "N_PARTS_FMT",     # %d/%d: digits and a slash, deliberately locale neutral
    "S_QR_PART_FMT",   # (SWEEP-03); ja/ko/tr/vi/zh already wrote "of" as "/"
    "W_WORD_N_FMT",    # %d/%d  %s_: same counter plus the typed-prefix echo
    # The coin path beside the dice one: same module, same judge, base 2. Born
    # under the English-only rule; English in the other twenty until the sweep.
    "W_METHOD_DICE_S", "W_METHOD_DICE_T", "W_COIN", "W_COIN_NOTE",
    "W_COIN_T", "W_COIN_S", "W_COIN_HEADS", "W_COIN_TAILS",
    # The SILENT tab's fact lines. Born under the English-only rule; English
    # in the other twenty until the sweep.
    "R_SP_FRESH", "R_SP_PRIV",
    # The derivation path explainer. The "?" beside the path on RECEIVE opened
    # the ADDRESS TYPE card, which answers a different question and left the
    # bench asking why. Born under the English-only rule.
    "R_PATH_H", "R_PATH_B",
    # The term line: the word TECHNICAL, and the real terms it introduces.
    # Every one is a standard's own name -- BIP numbers, PSBT, zpub -- which
    # is what every other coordinator shows and what a reader will meet
    # again outside this device. Born under the English-only rule.
    "G_TECHNICAL", "T_PATH_TERM", "T_SEED_TERM",
    # The trail's two segments on an explainer page, and the seed card's
    # facts. Born under the English-only rule.
    "G_TRAIL_SETUP", "H_TRAIL_TERMS",
    "W_WHATSEED_HEAD", "W_WHATSEED_F1_C", "W_WHATSEED_F1_V",
    "W_WHATSEED_F2_C", "W_WHATSEED_F2_V",
    # W_WHATSEED_B went from three paragraphs to one sentence pair, so the
    # twenty translations of the old shape are not translations of this
    # string -- and the newline-count gate is right to say so. Seeded with
    # the English, like any string born under the English-only rule.
    "W_WHATSEED_B",
    # The passphrase explainer, rebuilt on wt_explain. Born under the
    # English-only rule.
    "L_PPINTRO_HEAD", "L_PPINTRO_B", "L_PPINTRO_F1_C", "L_PPINTRO_F1_V",
    "L_PPINTRO_F2_C", "L_PPINTRO_F2_V", "L_PP_TYPE_IT", "T_PASS_TERM",
    # THIS DEVICE's four fact rows. Born under the English-only rule.
    "I_DEV_BUILD", "I_DEV_RADIO", "I_DEV_RANDOM", "I_DEV_ENC",
    "I_DEV_RADIO_ON", "I_DEV_RADIO_OFF",
    # DENOMINATION's sub, arriving on the DEVICE tab. Born under the
    # English-only rule; English in the other twenty until the sweep.
    "I_DENOM_SUB",
    "W_COIN_VERIFY_NOTE",
    # KEF backup strings: born under the English-only rule (translation is one
    # sweep AFTER the UI stops moving), so the other twenty carry the English
    # as a placeholder the sweep replaces. Remove these lines in that sweep.
    "L_KEF_TYPE_PROMPT",
    "L_KEF_PASS_NEW", "L_KEF_PASS_OPEN", "L_KEF_LOCKING", "L_KEF_UNLOCKING",
    "L_KEF_BAD", "L_KEF_FAIL", "L_KEF_WEAK_T", "L_KEF_WEAK_ACK",
    "I_ROW_KEF", "I_ROW_KEF_SUB", "I_KEF_WARN_S", "I_KEF_CHIP_QR",
    "I_KEF_W1_H", "I_KEF_W1_B", "I_KEF_W2_H", "I_KEF_W2_B",
    "I_KEF_MAKE_BTN", "I_KEF_SHOW_S", "I_KEF_SHOW_NOTE", "I_KEF_SD_BTN",
    "W_KEF_BAD_T", "W_KEF_BAD_S", "W_KEF_BAD_B",
    "W_KEF_SD_T", "W_KEF_SD_S", "W_KEF_SD_EMPTY", "W_KEF_SD_NONE_B",
    # The verified screen's body for a signer with NO passphrase: the same two
    # claims without naming one the owner does not have. Born under the
    # English-only rule.
    "W_VOK_B_NP",
    # What the envelope does NOT hold, shown only when a passphrase is in use.
    # Born under the English-only rule, like the block it sits in.
    "I_KEF_PP_H", "I_KEF_PP_B", "I_KEF_WARN_S_PP",
    # RECOVERY WORDS rebuilt on the section-tab chrome: two groups, PAPER and
    # ENCRYPTED, in place of two chips, a row wedged beside one of them and a
    # three paragraph body. Born under the English-only rule; English until the
    # sweep. Everything the page could reuse, it reuses -- these seven are the
    # tab labels and the row names that had no equivalent.
    "I_WTAB_PAPER", "I_WTAB_ENC", "I_WROW_SHOW", "I_WROW_SHOW_SUB",
    "I_WROW_CHECK", "I_WROW_KEF", "I_WROW_HOLDS",
    # The SD screen stops borrowing the firmware screen's caption for a byte
    # pair. English until the sweep. (I_ROW_KEF_SUB_FMT was here too, until
    # the row stopped naming the file it writes.)
    "G_SD_SPACE_CAP", "G_SD_ROW_WORDS_HERE",
    # The second refusal on the firmware screen: an image that passed the
    # secp256r1 check and was still refused, because its post quantum signature
    # was missing or wrong. It needed its own key rather than reusing
    # G_FW_FAIL_SIG_B, because a genuine KISS release from before the trailer
    # existed lands here, and telling that owner "the signature did not check
    # out" sends them hunting for a corrupt download. English until the sweep.
    "G_FW_FAIL_PQ_B",
    # KEYS and RECEIVE rebuilt on the section-tab chrome, borderless: a row is
    # a line with a rule under it, a tab is marked with brackets, a button is
    # an arrow with no box. Born under the English-only rule; English until the
    # sweep. Everything either screen could reuse, it reuses -- I_SEC_THIS_WALLET,
    # R_NEVER_HANDED, R_HANDED_ALREADY, R_SP_BTN and S_CMP_8 all ship already.
    # These eighteen are the ones with no equivalent.
    "K_FP_SUB", "K_CAP_PAIRING", "K_PAIR_SUB", "K_SP_SUB",
    "K_EXPL_COORD", "R_TAB_THIS", "R_ENLARGE", "R_PATH_CAP",
    "R_NEXT_ADDR", "R_LIST_COUNT", "R_TAB_SP", "R_ONE_EACH_SHORT", "R_USED_NOTE",
    "R_SP_ADDR_CAP", "R_SP_QR_SUB", "R_SP_EXPORT", "R_EXPL_SP",
    # RECEIVE's [ ? ] explainer, the last page to grow the mark. Born under
    # the English-only rule, like the block above.
    "R_HELP_HEAD", "R_HELP_BODY", "R_HELP_F1C", "R_HELP_F1V",
    "R_HELP_F2C", "R_HELP_F2V", "R_HELP_F3C", "R_HELP_F3V",
    # SIGN's [ ? ] explainer (it replaces the HOW SIGNING WORKS overlay) and
    # the paged file list's count line. Born under the English-only rule.
    "S_HELP_HEAD", "S_HELP_BODY", "S_HELP_F1C", "S_HELP_F1V",
    "S_HELP_F2C", "S_HELP_F2V", "S_HELP_F3C", "S_HELP_F3V",
    "S_FILES_COUNT", "S_OPEN_CAM",
    # These two were reworded in English when FROM SD CARD became the SD CARD
    # tab; the other twenty keep the old sense until the sweep.
    "S_FROM_SD", "N_OR_SD",
    # The erase card's paragraph, split into the claim PAIR the house rules
    # ask for -- one sentence stacking three claims was a wall of text and
    # overlapcheck said so. English until the sweep.
    "I_ERASE_H1", "I_ERASE_B1", "I_ERASE_H2", "I_ERASE_B2",
    # The THIS DEVICE row's sub-line. It used to carry two ASCII diagnostics
    # the screen behind it already prints, and never said the card was back
    # there. Born under the English-only rule; English until the sweep.
    "I_ROW_DEVICE_SUB",
    # The locked-backup scan, which replaced the seed-QR scan on both restore
    # doors. The old key's translations named a feature this signer no longer
    # has, so it was renamed rather than overwritten; English until the sweep.
    "W_SCAN_KEF_QR",
    # The method screen's first row. Same rule as the KEF block above: born
    # after the English-only rule, so the other twenty carry English until the
    # sweep. It needed its own keys because the row had been borrowing
    # W_CHOOSE_NEW / W_NEW_NOTE from the screen above it, where "NEW SEED
    # WORDS" against RESTORE is correct and must not move.
    "W_CHOOSE_MIX", "W_MIX_NOTE",
    # The checksum verdict, moved onto WRITE THESE DOWN where it matters.
    "W_WRITE_OK",
    # The locked-state explainer: reassurance for the five refusal renders.
    # Born under the English-only rule, like the KEF block above.
    "C_LOCKED_B", "C_LOCK_SOON",
    # Payee recognition on the verify screen. Born under the English-only rule,
    # like the KEF block above: the other twenty carry the English until the
    # sweep.
    "S_PAYEE_SEEN", "S_PAYEE_HELP",
    # The dice explainer, cut from four glossary terms to two claims. The old
    # key's translations described content that no longer exists, so it was
    # renamed rather than overwritten; English until the sweep.
    "W_DICE_HELP_B2",
    # The mix explainer, which gained a fourth source. Same reason as the line
    # above: the shape changed, so the key was renamed rather than overwritten
    # and the other twenty carry English until the sweep.
    "W_ENT_MIX_B2",
    # The audit chooser and the randomness audit. Born under the English-only
    # rule, like the KEF block above: the other twenty carry the English as a
    # placeholder the sweep replaces.
    "W_AUD_T", "W_AUD_S", "W_AUD_STAND",
    # What a coordinator says about which addresses the chain shows used, and
    # the Receive chip's third state for when none has said. Born under the
    # English-only rule, like the KEF block above: the other twenty carry the
    # English as a placeholder the sweep replaces.
    "R_USAGE_UNKNOWN", "R_CHAIN_UPTO_FMT", "R_CHAIN_CLEAN", "R_CHAIN_ASK",
    "R_UM_OTHER_KEYS", "R_UM_NO_CHANGE",
    # HOW YOUR KEYS WERE MADE: the record of which path produced this seed.
    # Born under the English-only rule, like the KEF block above.
    "W_MADE_T", "W_MADE_S", "W_MADE_CAP", "W_MADE_NONE", "W_MADE_ELSE",
    "W_MADE_NOREC",
    # SEED QR names the format, which Krux and SeedSigner print in English
    # in every language.
    "W_MADE_QR",
    "W_RNG_T", "W_RNG_S", "W_RNG_SRC", "W_RNG_SRC_SUB",
    "W_RNG_ON", "W_RNG_OFF",
    "W_RNG_WHY1_H", "W_RNG_WHY1_B", "W_RNG_WHY2_H", "W_RNG_WHY2_B",
    "W_RNG_NOSRC_B", "W_RNG_GO", "W_RNG_AGAIN",
    "W_RNG_CHI_CAP", "W_RNG_RANGE_CAP",
    "W_RNG_EVEN", "W_RNG_TOOEVEN", "W_RNG_RETRY", "W_RNG_PASS_NOTE",
    # The third network's own line on RECEIVE. Born under the English-only
    # rule, like the KEF block above: the other twenty carry the English as a
    # placeholder the sweep replaces. Its five siblings went when the chains
    # stopped being named four different ways -- kiss_net_name_of() prints the
    # name now, untranslated, because a chain's name is a proper noun.
    "R_ON_SIGNET",
    # The history switch: the Settings row, its chooser and the two truths the
    # ON row can tell. Born under the English-only rule, like the KEF block
    # above: the other twenty carry the English until the sweep.
    "I_ROW_HISTORY", "I_ROW_HISTORY_SUB", "I_SEC_HISTORY",
    "G_HIST_ON_BTN", "G_HIST_OFF_BTN",
    "G_HIST_ON_NOTE", "G_HIST_ON_NOTE_PLAIN", "G_HIST_OFF_NOTE",
    # CARD INFO behind the storage chooser: the action, the fact rows, and the
    # no-card pair's right block. Same rule as the block above.
    "G_SD_INFO_PILL", "G_SD_ROW_FREE", "G_SD_ROW_PSBT", "G_SD_ROW_SIGNED_FMT",
    "G_SD_ROW_FW", "G_SD_ROW_KEF", "G_SD_ROW_WORDS_MISSING",
    "G_SD_ABOUT_H", "G_SD_ABOUT_B",
    # SETTINGS rebuilt as section tabs: the five groups' row labels, sub-lines
    # and explainers, the dropdown notes, the NO UNDO card, the address type
    # help card and the attention chip. Born under the English-only rule, like
    # the KEF block above: the other twenty carry the English until the sweep.
    "I_TAB_SIGNER", "I_TAB_SECURITY", "I_TAB_BACKUP", "I_TAB_DEVICE",
    "I_ROW_DENOM",
    "I_WAYSIN_SHORT", "I_HIST_SHORT", "I_ROW_AUDIT", "I_AUDIT_SUB",
    "I_PERSIST_DEAD_SUB", "I_PERSIST_DEAD_VAL",
    "I_STORE_FLASH_SUB", "I_STORE_FLASH_ENC_SUB", "I_STORE_SD_SUB",
    "I_STORE_AMN_SUB", "I_EXPL_BACKUP",
    "I_CARD_SUB",
    "I_ROW_LANG", "I_LANG_SUB", "I_THEME_SUB", "I_ROW_FW", "I_FW_SUB",
    "I_ROW_DEVICE", "I_DEVICE_T",
    "I_ERASE_B", "I_ERASE_BTN", "I_ERASE_CAP",
    "I_BIP_T", "I_BIP_CLOSE", "I_BIP_44_NOTE", "I_BIP_49_NOTE",
    "I_BIP_84_NOTE",
    "I_POP_CHIP", "I_POP_NOTHING", "I_POP_KEEP", "I_POP_ERASE",
    "I_ATTN_1", "I_ATTN_N_FMT",
    # FIRMWARE rebuilt on the same borderless chrome as KEYS and RECEIVE. The
    # screen's subject is now WHICH VERSION REPLACES WHICH, drawn once and
    # reused on the offer, the confirm and the verdict, so the lines under it
    # needed captions and the trade needed a lamp. Born under the English-only
    # rule; English until the sweep. Everything the chain could reuse, it
    # reuses -- every G_FW_* heading and body, S_FILES_MORE_FMT, C_BACK and
    # C_CANCEL all ship in 21 locales already. These eleven had no equivalent.
    "G_FW_ROW_FILE", "G_FW_ROW_SIG", "G_FW_SIG_PROMISE",
    "G_FW_NEWER_LAMP", "G_FW_OLDER_LAMP",
    "G_FW_WHERE_CAP", "G_FW_WHERE_SHORT", "G_FW_DOWN_SHORT",
    "G_FW_KEEP_HOLDING", "G_FW_WRITING_FMT", "G_FW_BACKLIGHT",
    # The screen system's first page: KEYS re-weighted so the fingerprint is
    # the headline (the hero, its caption and the line naming who to check it
    # against), the other facts opening plain-sentence definitions in place,
    # a standing statement in the band, and the [ ? ] explainer tab with its
    # one-time hint. Born under the English-only rule; English until the
    # sweep. C_CALLED_FMT and C_HELP_HINT are device-wide: every definition
    # ends on a CALLED: line and every page grows the same [ ? ].
    "K_FP_HERO_CAP", "K_FP_HERO_SUB", "K_STANDING",
    "K_NET_PLAIN_MAIN", "K_NET_PLAIN_TEST",
    "K_TYPE_PLAIN", "K_TYPE_TERM_FMT", "K_ADDR_PLAIN", "K_ADDR_TERM",
    "K_ADDR_SUB",
    "K_HELP_HEAD", "K_HELP_BODY",
    "K_HELP_F1C", "K_HELP_F1V", "K_HELP_F2C", "K_HELP_F2V",
    "K_HELP_F3C", "K_HELP_F3V",
    "C_HELP_HINT", "C_CALLED_FMT",
    # The gate (shape 4): the two captions every gate shares, the erase
    # gate's sentence, and the loss named by its fingerprint. Born under
    # the English-only rule; English until the sweep.
    "C_SURVIVES", "C_NOT_SURVIVES", "G_WIPE_CANT", "G_WIPE_GOES_FMT",
    "G_ERASED_NEXT", "G_NOERASE_NEXT",
    # The word grid (shape 3) and the WT_WARN gate now standing in front
    # of SHOW THE WORDS. Born under the English-only rule; English until
    # the sweep.
    "W_GRID_WARN", "W_SHOW_SENT", "W_SHOW_SURV", "W_SHOW_GOES",
    "W_HOLD_SHOW",
    "K_SPGATE_SENT", "K_SPGATE_SURV", "K_SPGATE_GOES",
    "K_COORD_NONE", "K_COORD_NONE_B",
    # The SETTINGS [ ? ] explainer. Born under the English-only rule;
    # English until the sweep.
    "G_HELP_HEAD", "G_HELP_BODY", "G_HELP_F1C", "G_HELP_F1V",
    "G_HELP_F2C", "G_HELP_F2V", "G_HELP_F3C", "G_HELP_F3V",
    # The storage gate and its outcomes. Born under the English-only
    # rule; English until the sweep.
    "G_STOGATE_SENT_SD", "G_STOGATE_SENT_AMN", "G_STOGATE_SENT_FLASH",
    "G_STOGATE_SURV", "G_STOGATE_GOES", "G_STOGATE_GOES_AMN",
    "G_STORAGE_OK_NEXT", "G_STORAGE_OK_NEXT_AMN",
    "G_STORAGE_CLEANUP_NEXT", "G_STORAGE_FAIL_NEXT",
    # The gap-limit caution and its explainer. Born under the English-only
    # rule; English in the other twenty until the sweep.
    "S_C_GAPCH", "S_WHY_GAPCH",
    # SETTINGS rebuilt on the KEYS page's definition list: the words row's
    # state as a word instead of a glyph, the amnesic persist row's in-place
    # reason, and the restore lesson that replaced the fingerprint card on
    # BACKUP. Born under the English-only rule; English in the other twenty
    # until the sweep.
    "I_PERSIST_DEAD_PLAIN", "I_WORDS_OK_VAL", "I_WORDS_NO_VAL",
    "I_RESTORE_CAP", "I_RESTORE_VAL", "I_RESTORE_PLAIN",
    # DETAILS rebuilt as a deck, one subject per tab. Born under the
    # English-only rule; English in the other twenty until the sweep.
    "S_D_TAB_INS", "S_D_TAB_OUTS", "S_D_TAB_TX",
    # The signing handoff, which stopped naming one coordinator by brand, and
    # the SD note on the storage chooser, which gained the consequence of
    # being device-bound. Both say something the old wording did not, so the
    # twenty translations of the old sentence are not translations of these:
    # English until the sweep. S_STEP_OPEN is above, already English-only.
    "S_QR_SUB", "S_COORD_SAVE", "W_SD_NOTE",
}


# The generated tables are written only on a clean run, so an ERROR used to
# leave the LAST GOOD ONES on disk: exit 1, a message nobody had to read, and
# main/i18n_tables.c still full of yesterday's strings. Everything downstream
# then measured a build that no longer matched i18n/*.json -- the sim, the fit
# gate, the walk, the 21 locale sweep -- and each of them reported clean about
# strings that were not on the device. It cost a wrong reading in the middle of
# the translation sweep: two locales had been applied, the generator had
# refused on a THIRD, and the gates were still showing the wording from before
# any of them.
#
# So a refusal now POISONS the tables instead of leaving them. One #error line
# on top of the file they already are: nothing is lost, git diff shows one
# added line, no build can succeed, and the next clean run overwrites the whole
# file and takes the line with it. A gate that cannot be ignored is the only
# kind worth having here -- exactly the argument the attribution hook makes.
POISON = "#error i18n tables are STALE"


def poison(why):
    f = ROOT / "main" / "i18n_tables.c"
    if not f.exists():
        return
    cur = f.read_text(encoding="utf-8")
    if cur.startswith(POISON):
        return
    f.write_text(
        f"{POISON} -- gen_i18n.py refused to write them.\n"
        f"// {why}\n"
        f"// Fix the string above, run tools/gen_i18n.py again, and this file\n"
        f"// is rewritten without these lines. Nothing below has changed; it is\n"
        f"// the last good build, which is why it must not compile.\n" + cur,
        encoding="utf-8")
    print("gen_i18n: main/i18n_tables.c POISONED -- it holds the last good "
          "strings, so nothing may build against it until this is fixed",
          file=sys.stderr)


# Until the first official release only English is kept current. By default a
# locale line that is missing or no longer matches English's shape falls back
# to English with a warning. --strict (or KISS_I18N_STRICT=1) refuses instead,
# and is what a release build runs, after the one translation pass.
STRICT = "--strict" in sys.argv[1:] or os.environ.get("KISS_I18N_STRICT") == "1"


def main():
    errors = []
    warnings = []
    english_until_release = set()

    for stem, want in FROZEN_NVS.items():
        stems = [l[0] for l in LOCALES]
        if stem not in stems or stems.index(stem) != want:
            errors.append(f"FROZEN_NVS: shipped locale {stem} must stay at "
                          f"enum value {want} (NVS 'lang' stores that byte); "
                          f"LOCALES is APPEND ONLY")

    for i, (stem, *_rest) in enumerate(LOCALES):
        for gone, num in RETIRED_NVS.items():
            if i == num and stem != gone:
                errors.append(f"RETIRED_NVS: {stem} would take number {num}, "
                              f"which devices that chose {gone} still hold; "
                              f"put {gone} back first or keep the list short of it")
            if stem == gone and i != num:
                errors.append(f"RETIRED_NVS: {gone} must come back at number "
                              f"{num}, not {i}")

    en = load("en")
    if en is None:
        print("FATAL: i18n/en.json missing", file=sys.stderr)
        return 1
    keys = list(en.keys())
    en_specs = {k: SPEC_RE.findall(v) for k, v in en.items()}

    tables = {}
    for stem, ident, fc, _nat in LOCALES:
        data = load(stem) if stem != "en" else en
        if data is None:
            warnings.append(f"{stem}: no i18n/{stem}.json yet, falling back to English")
            data = en
        missing = [k for k in keys if k not in data]
        extra = [k for k in data if k not in en]
        if missing and STRICT:
            errors.append(f"{stem}: missing keys: {', '.join(missing[:8])}"
                          + (" ..." if len(missing) > 8 else ""))
        if extra:
            (errors if STRICT else warnings).append(
                f"{stem}: unknown keys: {', '.join(extra[:8])}")
        fell_back = []
        for k in keys:
            v = data.get(k, en[k])
            # Development mode: a line English gained or reshaped since the
            # last translation pass shows in English in this locale, so an
            # English change never waits on 23 translations. A translation
            # whose printf specifiers no longer match is never used.
            if (not STRICT and stem != "en"
                    and (k not in data
                         or SPEC_RE.findall(v) != en_specs[k]
                         or v.count("\n") != en[k].count("\n"))):
                fell_back.append(k)
                english_until_release.add(k)
                v = en[k]
            v = v.replace(" ", " ")  # narrow nbsp -> nbsp (fr numbers)
            if "–" in v or "—" in v:
                errors.append(f"{stem}:{k}: em/en dash (house style: use , or :)")
            if SPEC_RE.findall(v) != en_specs[k]:
                errors.append(f"{stem}:{k}: printf specifiers differ from en "
                              f"({SPEC_RE.findall(v)} vs {en_specs[k]})")
            if v.count("\n") != en[k].count("\n"):
                errors.append(f"{stem}:{k}: {v.count(chr(10))} newlines vs "
                              f"{en[k].count(chr(10))} in en; a shape mismatch "
                              f"means the translation follows an older en "
                              f"(caught L_WARN_B stale in 20 locales)")
            if stem != "en" and len(v) > max(12, len(en[k]) * 1.4):
                warnings.append(f"{stem}:{k}: {len(v)} chars vs {len(en[k])} en "
                                f"(+{len(v)*100//max(1,len(en[k]))-100}%), may overflow")
            if k.endswith("_FMT") and len(v.encode("utf-8")) + 16 > 190:
                errors.append(f"{stem}:{k}: formatted result can exceed the C "
                              f"buffers (~190 bytes incl. numbers); shorten it")
            brand = APP_NAME_RE.search(v)
            if brand and k not in APP_NAME_OK:
                errors.append(f"{stem}:{k}: names a coordinator brand "
                              f"({brand.group(0)}), and only "
                              f"{' and '.join(sorted(APP_NAME_OK))} may. "
                              f"Every other screen says 'your coordinator', "
                              f"because nothing outside pairing knows which "
                              f"one this owner runs")
            if fc == "lat":
                bad = sorted({ch for ch in v if not lat_covered(ch) and ch != "\n"})
                if bad:
                    errors.append(f"{stem}:{k}: chars outside the lat font ranges "
                                  f"(would HANG LVGL): {' '.join(f'U+{ord(c):04X} {c}' for c in bad)}")
            data[k] = v
        tables[ident] = data
        if fell_back:
            warnings.append(f"{stem}: {len(fell_back)} keys in English until the "
                            f"release translation pass: {', '.join(fell_back[:6])}"
                            + (" ..." if len(fell_back) > 6 else ""))

    # ---- untranslated: byte identical to English in EVERY other locale ----
    #
    # A key that was never translated passes every other check in this file: it
    # exists in all 21 files, so the count reads "494 keys x 21 locales" and
    # looks finished. 62 keys were sitting like that, including the WALLET and
    # SETTINGS row labels every owner reads on every visit, and the whole seed
    # entropy flow. Nobody noticed because nothing asked.
    #
    # One locale matching English is normal and says nothing (Dutch "Network",
    # German "Wallet"). ALL TWENTY matching is not a coincidence, it is a string
    # that was added and never handed to the translators.
    en_ident = next(i for s, i, _f, _n in LOCALES if s == "en")
    for k in keys:
        if not en[k].strip() or k in UNTRANSLATED_OK or k in english_until_release:
            continue
        if all(tables[i].get(k) == en[k] for _s, i, _f, _n in LOCALES if i != en_ident):
            errors.append(f"{k}: identical to English in all {len(LOCALES)-1} other "
                          f"locales, so it was never translated: {en[k][:48]!r}. "
                          f"Translate it, or add it to UNTRANSLATED_OK with a reason")

    for w in warnings:
        print(f"warn: {w}")
    if errors:
        for e in errors:
            print(f"ERROR: {e}", file=sys.stderr)
        poison(errors[0])
        return 1

    # ---- main/i18n_keys.h ----
    h = [GEN_HDR, "#pragma once\n\n", "enum {\n"]
    h += [f"    STR_{k},\n" for k in keys]
    h += ["    STR_N\n", "};\n\n"]
    h += ["// Locale ids: order = i18n_tables[] = the persisted NVS 'lang'\n"
          "// value. APPEND ONLY (FROZEN_NVS in gen_i18n.py enforces it).\n",
          "enum {\n"]
    h += [f"    I18N_{ident.upper()}{' = 0' if i == 0 else ''},\n"
          for i, (_s, ident, _fc, _n) in enumerate(LOCALES)]
    h += ["    I18N_LANG_N\n", "};\n"]
    (ROOT / "main" / "i18n_keys.h").write_text("".join(h), encoding="utf-8")

    # ---- main/i18n_tables.c ----
    c = [GEN_HDR, '#include "i18n.h"\n\n']
    for stem, ident, _fc, _nat in LOCALES:
        c.append(f"static const char *const tbl_{ident}[STR_N] = {{\n")
        for k in keys:
            c.append(f'    [STR_{k}] = "{c_escape(tables[ident][k])}",\n')
        c.append("};\n\n")
    c.append("const char *const *const i18n_tables[I18N_LANG_N] = {\n")
    for stem, ident, _fc, _nat in LOCALES:
        c.append(f"    tbl_{ident},\n")
    c.append("};\n\n")

    # locale metadata (code / native picker name / font class) + the picker's
    # display order - all derived from LOCALES so the manifest is one place
    c.append("const i18n_lang_t i18n_langs[I18N_LANG_N] = {\n")
    for stem, ident, fc, native in LOCALES:
        c.append(f'    [I18N_{ident.upper()}] = {{"{stem}", '
                 f'"{c_escape(native)}", I18N_FC_{fc.upper()}}},\n')
    c.append("};\n\n")
    c.append("// alphabetical, es/pt variants adjacent, non-Latin scripts last\n")
    c.append("const uint8_t i18n_pick_order[I18N_LANG_N] = {\n")
    for i in pick_order():
        c.append(f"    I18N_{LOCALES[i][1].upper()},\n")
    c.append("};\n")
    (ROOT / "main" / "i18n_tables.c").write_text("".join(c), encoding="utf-8")

    # ---- glyph inventories per font class (fed to lv_font_conv) ----
    # CJK subsets = exactly the characters that locale's strings + native
    # picker name use. Regenerate the fonts whenever these files change, or
    # new glyphs will be missing at runtime (= LVGL hang, see LAT_RANGES note).
    fontdir = ROOT / "tools" / "fonts"
    fontdir.mkdir(parents=True, exist_ok=True)
    classes = {}
    for stem, ident, fc, native in LOCALES:
        cs = classes.setdefault(fc, set())
        cs.update(ch for ch in native if ord(ch) > 0x7F)
        for k in keys:
            cs.update(ch for ch in tables[ident][k] if ord(ch) > 0x7F)
    # NOT lat. gen_fonts.sh builds the Latin faces from the hardcoded LAT range
    # list (0x20-0x7E, 0xA0-0xFF, 0x100-0x17F, ...) passed as -r, and cats
    # glyphs_$L.txt only inside its `for L in ja ko zh` loops -- so glyphs_lat.txt
    # had no reader anywhere in the repo. It looked like a signal and was not:
    # a translation adding oe gained a character in that file, forced nothing,
    # and cost a false "the device draws a blank box" before the cmap was read.
    # The question it seemed to answer is already answered, as a hard error and
    # not a diff to eyeball -- lat_covered() above, at the per-string check.
    for fc, cs in classes.items():
        if fc == "lat":
            continue
        txt = "".join(sorted(cs))
        (fontdir / f"glyphs_{fc}.txt").write_text(txt + "\n", encoding="utf-8")
        print(f"glyphs_{fc}.txt: {len(cs)} non-ASCII glyphs")

    # tile-title glyphs (H_TILE_*) for the 23px home fonts: keep these
    # subsets tiny, the 23px size exists only for the four home tiles
    for stem, ident, fc, _nat in LOCALES:
        if fc == "lat":
            continue
        cs = set()
        for k in keys:
            if k.startswith("H_TILE_"):
                cs.update(ch for ch in tables[ident][k] if ord(ch) > 0x7F)
        (fontdir / f"glyphs_tile_{fc}.txt").write_text("".join(sorted(cs)) + "\n",
                                                       encoding="utf-8")
        print(f"glyphs_tile_{fc}.txt: {len(cs)} glyphs")

    n_locales = len(LOCALES)
    print(f"OK: {len(keys)} keys x {n_locales} locales")
    return 0


if __name__ == "__main__":
    sys.exit(main())
