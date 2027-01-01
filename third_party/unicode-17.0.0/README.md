# Unicode Character Database 17.0.0

Unmodified files from https://www.unicode.org/Public/17.0.0/ucd/ under
the Unicode License v3 (LICENSE, from https://www.unicode.org/license.txt).

UnicodeData.txt supplies simple upper and lower mappings. SpecialCasing.txt
adds full mappings and the Final_Sigma rule. DerivedCoreProperties.txt
supplies Cased and Case_Ignorable for its context. CaseFolding.txt supplies
the C and S mappings for regex. Locale tailoring is excluded.

The properties of `\p{...}` in a regex come from UnicodeData.txt (categories
and Bidi_Mirrored), Scripts.txt, ScriptExtensions.txt, PropList.txt,
DerivedCoreProperties.txt, DerivedNormalizationProps.txt and emoji-data.txt
(from ucd/emoji/). PropertyAliases.txt and PropertyValueAliases.txt give their
names.

Run `rl run unicode.generate` from caldril-system and verify with
`rl run unicode.check`. Upgrade all files together and review the
conditional rules and portable expectations when changing versions.
