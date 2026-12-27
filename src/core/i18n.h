#ifndef ABS_I18N_H
#define ABS_I18N_H

/*
 * The text in the language of the reader. Texts are looked up by the English
 * one, so a text without a translation shows in English. All of them are in
 * src/core/lang.inc; scripts/check-texts.py makes sure of that.
 */
const char *tr(const char *english)
#ifdef __GNUC__
    __attribute__((format_arg(1)))
#endif
    ;

/* `code` as currentLang() gives it: "sk", "de_DE". Unknown means English. */
void abs_set_language(const char *code);

#endif /* ABS_I18N_H */
