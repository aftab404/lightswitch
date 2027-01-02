// The search from Sources/Fuzzy.swift. No Windows headers, so check.cpp can run it anywhere.
// Works on code points where Swift works on whole characters: an accent typed as its own code point is one extra
// letter to skip, which only ever costs a point or two.
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// What a character is, and what it's compared as.
namespace chars {
/// Case- and accent-insensitive form ("Ü" -> "u"). One in, one out, so match positions fit the original text.
char32_t fold(char32_t c);
bool isLetter(char32_t c);
bool isNumber(char32_t c);
bool isSpace(char32_t c);
bool isUpper(char32_t c);
bool isLower(char32_t c);
/// Code points, whether wchar_t is UTF-16 (Windows) or UTF-32.
std::u32string decode(std::wstring_view text);
}

namespace fuzzy {
struct Match {
    int score = 0;
    std::vector<int> positions;
};

/// Text prepared for matching once, for lists searched on every keystroke (a few hundred browser tabs).
struct Text {
    std::u32string normalized;
    std::vector<int> bonus;

    Text() = default;
    explicit Text(std::u32string_view characters);
    /// Just the characters from `from` up to `to`.
    Text part(size_t from, size_t to) const;
    /// Whether a word starts at `j`, also after a quote, "#" or emoji. Any letter of a script without capitals can start one:
    /// Chinese, Japanese and Thai have no spaces between words, and Korean often doesn't.
    bool startsWord(int j) const;
};

/// The shortest term `typoMatch` tries. In shorter ones a single changed letter makes another word.
constexpr int minimumTypoTerm = 4;
/// The longest term the typo fallbacks try. A long paste would otherwise cost a search per letter on every row.
constexpr int maximumTypoTerm = 32;
/// Added to every `typoMatch` score, so a match with a typo ranks below every match without one.
constexpr int typoScoreBase = -1'000'000;

/// What `match` takes off for skipping the characters between two matched ones.
int gapPenalty(int from, int to);

/// The best alignment of `pattern` as a subsequence of `text`: word starts and consecutive runs score higher, gaps
/// lower. With `startingAWord`, only matches whose first character starts a word count.
std::optional<Match> match(std::u32string_view pattern, const Text& text, bool startingAWord = false);

/// Where `pattern` appears unbroken in `text`, scored the way `match` scores such a run.
std::optional<Match> substringMatch(std::u32string_view pattern, const Text& text, const std::function<bool(int)>& allowedStart);

/// For a term that matches nothing as typed: the start of a word in `text` that's a typo or two away, as in "cusror"
/// for "Cursor". One wrong, missing, extra or swapped letter is allowed in a term of 4 to 7 letters, two from 8 on. The
/// first letter has to be right, or swapped with the second.
std::optional<Match> typoMatch(std::u32string_view pattern, const Text& text);
}
