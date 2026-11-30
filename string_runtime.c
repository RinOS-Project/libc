/* RinOS libc string runtime state shared by all translation units. */

#define RIN_STRING_IMPLEMENTATION 1
#define RIN_STRING_RUNTIME_IMPLEMENTATION 1
#define RIN_WCHAR_IMPLEMENTATION 1
#include "string.h"
#include "stdlib.h"
#include "locale.h"
#include "wchar.h"
#include "stdlib.h"
#include "../libunicode/rin_unicode.h"

void* memccpy(void* destination, const void* source, int stop_byte,
              size_t size) {
    unsigned char* output = (unsigned char*)destination;
    const unsigned char* input = (const unsigned char*)source;
    const unsigned char stop = (unsigned char)stop_byte;
    while (size != 0u) {
        unsigned char value = *input++;
        *output++ = value;
        --size;
        if (value == stop) return output;
    }
    return NULL;
}

void* memmem(const void* haystack, size_t haystack_length,
             const void* needle, size_t needle_length) {
    const unsigned char* bytes = (const unsigned char*)haystack;
    const unsigned char* pattern = (const unsigned char*)needle;
    size_t offset;
    if (needle_length == 0u) return (void*)(__UINTPTR_TYPE__)haystack;
    if (haystack_length < needle_length) return NULL;
    for (offset = 0u; offset <= haystack_length - needle_length; ++offset) {
        size_t index = 0u;
        while (index < needle_length &&
               bytes[offset + index] == pattern[index])
            ++index;
        if (index == needle_length)
            return (void*)(__UINTPTR_TYPE__)(bytes + offset);
    }
    return NULL;
}

void* memset_explicit(void* memory, int value, size_t size) {
    volatile unsigned char* output = (volatile unsigned char*)memory;
    const unsigned char byte = (unsigned char)value;
    void* result = memory;
    while (size != 0u) {
        *output++ = byte;
        --size;
    }
    return result;
}

char* strdup(const char* string) {
    size_t length = 0u;
    char* copy;
    if (!string) return NULL;
    while (string[length] != '\0') {
        if (length == SIZE_MAX - 1u) {
            errno = ENOMEM;
            return NULL;
        }
        ++length;
    }
    copy = (char*)malloc(length + 1u);
    if (!copy) {
        errno = ENOMEM;
        return NULL;
    }
    for (size_t index = 0u; index <= length; ++index)
        copy[index] = string[index];
    return copy;
}

char* strndup(const char* string, size_t size) {
    size_t length = 0u;
    char* copy;
    if (!string) return NULL;
    while (length < size && string[length] != '\0') {
        if (length == SIZE_MAX - 1u) {
            errno = ENOMEM;
            return NULL;
        }
        ++length;
    }
    copy = (char*)malloc(length + 1u);
    if (!copy) {
        errno = ENOMEM;
        return NULL;
    }
    for (size_t index = 0u; index < length; ++index)
        copy[index] = string[index];
    copy[length] = '\0';
    return copy;
}

char* strchrnul(const char* string, int character) {
    while (*string && (unsigned char)*string != (unsigned char)character)
        ++string;
    return (char*)(__UINTPTR_TYPE__)string;
}

void* mempcpy(void* destination, const void* source, size_t size) {
    unsigned char* output = (unsigned char*)destination;
    const unsigned char* input = (const unsigned char*)source;
    void* end = destination;
    while (size != 0u) {
        *output++ = *input++;
        --size;
        end = output;
    }
    return end;
}

wchar_t* wcschrnul(const wchar_t* string, wchar_t character) {
    while (*string != L'\0' && *string != character) ++string;
    return (wchar_t*)(__UINTPTR_TYPE__)string;
}

wchar_t* wmempcpy(wchar_t* destination, const wchar_t* source,
                  size_t count) {
    wchar_t* output = destination;
    wchar_t* end = destination;
    while (count != 0u) {
        *output++ = *source++;
        --count;
        end = output;
    }
    return end;
}

static _Thread_local char* g_rin_strtok_last;

char* strtok(char* input, const char* delimiters) {
    char* cursor = input ? input : g_rin_strtok_last;
    char* token;

    if (!cursor) return NULL;
    while (*cursor) {
        const char* delimiter = delimiters;
        int matched = 0;
        while (*delimiter) {
            if (*cursor == *delimiter++) {
                matched = 1;
                break;
            }
        }
        if (!matched) break;
        ++cursor;
    }
    if (!*cursor) {
        g_rin_strtok_last = NULL;
        return NULL;
    }

    token = cursor;
    while (*cursor) {
        const char* delimiter = delimiters;
        while (*delimiter) {
            if (*cursor == *delimiter++) {
                *cursor = '\0';
                g_rin_strtok_last = cursor + 1;
                return token;
            }
        }
        ++cursor;
    }
    g_rin_strtok_last = NULL;
    return token;
}

int strcoll(const char* left, const char* right) {
    return rin_locale_current_strcoll(left, right);
}

size_t strxfrm(char* destination, const char* source, size_t capacity) {
    return rin_locale_current_strxfrm(destination, source, capacity);
}

int strcoll_l(const char* left, const char* right, locale_t locale) {
    return rin_locale_strcoll(locale, left, right);
}

size_t strxfrm_l(char* destination, const char* source, size_t capacity,
                 locale_t locale) {
    return rin_locale_strxfrm(locale, destination, source, capacity);
}

/* Japanese (LC_MESSAGES=ja) translations of the POSIX core errno set.
 * Entries not listed here fall back to the C-locale message. */
static const char* rin_strerror_ja_message(int errnum) {
    switch (errnum) {
        case 1:   return "操作は許可されていません";
        case 2:   return "そのようなファイルまたはディレクトリはありません";
        case 3:   return "そのようなプロセスはありません";
        case 4:   return "システムコールが割り込まれました";
        case 5:   return "入出力エラーです";
        case 6:   return "そのようなデバイスまたはアドレスはありません";
        case 7:   return "引数リストが長すぎます";
        case 8:   return "実行形式が正しくありません";
        case 9:   return "不正なファイル記述子です";
        case 10:  return "子プロセスがありません";
        case 11:  return "リソースは一時的に利用できません";
        case 12:  return "メモリが不足しています";
        case 13:  return "許可がありません";
        case 14:  return "不正なアドレスです";
        case 16:  return "デバイスまたはリソースがビジーです";
        case 17:  return "ファイルが存在します";
        case 18:  return "デバイス間のリンクです";
        case 19:  return "そのようなデバイスはありません";
        case 20:  return "ディレクトリではありません";
        case 21:  return "ディレクトリです";
        case 22:  return "引数が不正です";
        case 23:  return "ファイルテーブルがオーバーフローしました";
        case 24:  return "開いているファイルが多すぎます";
        case 25:  return "デバイスに対して不適切な ioctl です";
        case 26:  return "テキストファイルがビジーです";
        case 27:  return "ファイルが大きすぎます";
        case 28:  return "デバイスに空き領域がありません";
        case 29:  return "不正なシークです";
        case 30:  return "読み取り専用のファイルシステムです";
        case 31:  return "リンクが多すぎます";
        case 32:  return "パイプが壊れています";
        case 33:  return "数学関数の定義域外の引数です";
        case 34:  return "数値結果が範囲外です";
        case 35:  return "リソースのデッドロックが発生します";
        case 36:  return "ファイル名が長すぎます";
        case 37:  return "利用可能なロックがありません";
        case 38:  return "関数は実装されていません";
        case 39:  return "ディレクトリが空ではありません";
        case 40:  return "シンボリックリンクが多すぎます";
        case 88:  return "不正なバイト列です";
        case 110: return "接続がタイムアウトしました";
        case 125: return "操作はキャンセルされました";
        default:  return NULL;
    }
}

/* French (LC_MESSAGES=fr) translations of a core errno subset.  Entries not listed here
 * fall back to the C-locale message. */
static const char* rin_strerror_fr_message(int errnum) {
    switch (errnum) {
        case 1:  return "Opération non permise";
        case 2:  return "Aucun fichier ou dossier de ce type";
        case 3:  return "Aucun processus de ce type";
        case 4:  return "Appel système interrompu";
        case 5:  return "Erreur d'entrée/sortie";
        case 9:  return "Descripteur de fichier invalide";
        case 10: return "Pas de processus enfant";
        case 11: return "La ressource est temporairement indisponible";
        case 12: return "Mémoire épuisée";
        case 13: return "Permission refusée";
        case 17: return "Le fichier existe";
        case 18: return "Lien entre périphériques différents";
        case 20: return "Ce n'est pas un dossier";
        case 21: return "Est un dossier";
        case 22: return "Argument invalide";
        case 28: return "Plus d'espace disponible sur le périphérique";
        case 30: return "Système de fichiers en lecture seule";
        case 32: return "Tube rompu";
        case 36: return "Nom de fichier trop long";
        case 39: return "Le dossier n'est pas vide";
        default: return NULL;
    }
}

/* The locale name is "ja" or "fr", optionally followed by a codeset or modifier. */
static int rin_locale_name_is(const char* name, char a, char b) {
    if (name == NULL || name[0] != a || name[1] != b) return 0;
    return name[2] == '\0' || name[2] == '_' || name[2] == '.' || name[2] == '@';
}

/* Translated text for a locale's LC_MESSAGES category, or NULL when the locale has no
 * catalog or the errno has no translation. */
static const char* rin_strerror_translated(locale_t locale, int errnum) {
    const char* name = rin_locale_l_name(locale, LC_MESSAGES);
    if (rin_locale_name_is(name, 'j', 'a')) return rin_strerror_ja_message(errnum);
    if (rin_locale_name_is(name, 'f', 'r')) return rin_strerror_fr_message(errnum);
    return NULL;
}

/* The C-locale text, owned per thread.  Kept local so the runtime does not call
 * back into the inline strerror() that consults this file's hook. */
static const char* rin_strerror_english(int errnum) {
    static _Thread_local char unknown[_RIN_STRERROR_UNKNOWN_MESSAGE_CAPACITY];
    const char* known = _rin_strerror_known_message(errnum);
    if (known) return known;
    (void)_rin_strerror_unknown_message(errnum, unknown);
    return unknown;
}

const char* strerror_l(int errnum, locale_t locale) {
    const char* translated = rin_strerror_translated(locale, errnum);
    return translated ? translated : rin_strerror_english(errnum);
}

/* Hook used by the inline strerror(): the thread's current locale, when it has a
 * translation for errnum.  NULL keeps the C-locale text. */
const char* rin_strerror_thread_locale(int errnum) {
    locale_t current = uselocale((locale_t)0);
    return rin_strerror_translated(current, errnum);
}

size_t strlcpy(char* destination, const char* source, size_t size) {
    size_t source_length = 0u;
    size_t copied = 0u;
    while (source[source_length] != '\0') ++source_length;
    if (size != 0u) {
        while (copied < size - 1u && source[copied] != '\0') {
            destination[copied] = source[copied];
            ++copied;
        }
        destination[copied] = '\0';
    }
    return source_length;
}

size_t strlcat(char* destination, const char* source, size_t size) {
    size_t destination_length = 0u;
    size_t source_length = 0u;
    size_t copied = 0u;
    while (destination_length < size &&
           destination[destination_length] != '\0')
        ++destination_length;
    while (source[source_length] != '\0') ++source_length;
    if (destination_length == size) return size + source_length;
    while (copied < size - destination_length - 1u &&
           source[copied] != '\0') {
        destination[destination_length + copied] = source[copied];
        ++copied;
    }
    destination[destination_length + copied] = '\0';
    return destination_length + source_length;
}

size_t wcsnlen(const wchar_t* string, size_t maxlen) {
    size_t length = 0u;
    while (length < maxlen && string[length] != L'\0') ++length;
    return length;
}

wchar_t* wcsdup(const wchar_t* string) {
    const size_t max_elements = SIZE_MAX / sizeof(wchar_t);
    size_t length = 0u;
    wchar_t* copy;
    while (string[length] != L'\0') {
        if (length >= max_elements - 1u) {
            errno = ENOMEM;
            return NULL;
        }
        ++length;
    }
    copy = (wchar_t*)malloc((length + 1u) * sizeof(wchar_t));
    if (copy == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    for (size_t index = 0u; index <= length; ++index)
        copy[index] = string[index];
    return copy;
}

size_t wcslcpy(wchar_t* destination, const wchar_t* source, size_t size) {
    size_t source_length = 0u;
    size_t copied = 0u;
    while (source[source_length] != L'\0') ++source_length;
    if (size != 0u) {
        while (copied < size - 1u && source[copied] != L'\0') {
            destination[copied] = source[copied];
            ++copied;
        }
        destination[copied] = L'\0';
    }
    return source_length;
}

size_t wcslcat(wchar_t* destination, const wchar_t* source, size_t size) {
    size_t destination_length = 0u;
    size_t source_length = 0u;
    size_t copied = 0u;
    while (destination_length < size &&
           destination[destination_length] != L'\0')
        ++destination_length;
    while (source[source_length] != L'\0') ++source_length;
    if (destination_length == size) return size + source_length;
    while (copied < size - destination_length - 1u &&
           source[copied] != L'\0') {
        destination[destination_length + copied] = source[copied];
        ++copied;
    }
    destination[destination_length + copied] = L'\0';
    return destination_length + source_length;
}
