#include "fuzzy.h"
#include <algorithm>
#include <climits>
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#else
#include <cwctype>
#endif

// MARK: Characters

namespace chars {
#ifdef _WIN32
static WORD type(char32_t c) {
    if (c > 0xFFFF) return c >= 0x20000 ? C1_ALPHA : 0; // beyond the BMP: Han ideographs are letters, emoji aren't
    WCHAR unit = WCHAR(c);
    WORD type = 0;
    GetStringTypeW(CT_CTYPE1, &unit, 1, &type);
    return type;
}
bool isLetter(char32_t c) { return type(c) & C1_ALPHA; }
bool isNumber(char32_t c) { return type(c) & C1_DIGIT; }
bool isSpace(char32_t c) { return type(c) & C1_SPACE; }
bool isUpper(char32_t c) { return type(c) & C1_UPPER; }
bool isLower(char32_t c) { return type(c) & C1_LOWER; }

static WCHAR foldUnit(WCHAR c) {
    // Only alphabets with accents: Korean syllables would come apart into letters.
    if (c < 0x1100 || (c >= 0x1E00 && c < 0x2000)) {
        WCHAR parts[8];
        if (NormalizeString(NormalizationD, &c, 1, parts, 8) > 0) c = parts[0];
    }
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, &c, 1, &c, 1, nullptr, nullptr, 0);
    return c;
}
char32_t fold(char32_t c) {
    if (c < 0x80) return c >= 'A' && c <= 'Z' ? c + 32 : c;
    if (c > 0xFFFF) return c;
    static WCHAR known[0x10000]; // every title is folded each time the panel opens
    if (!known[c]) known[c] = foldUnit(WCHAR(c));
    return known[c];
}
#else
// For running the checks elsewhere. Accents are only folded on Windows.
bool isLetter(char32_t c) { return iswalpha(wint_t(c)); }
bool isNumber(char32_t c) { return iswdigit(wint_t(c)); }
bool isSpace(char32_t c) { return iswspace(wint_t(c)); }
bool isUpper(char32_t c) { return iswupper(wint_t(c)); }
bool isLower(char32_t c) { return iswlower(wint_t(c)); }
char32_t fold(char32_t c) { return char32_t(towlower(wint_t(c))); }
#endif

std::u32string decode(std::wstring_view text) {
    std::u32string result;
    result.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++) {
        char32_t c = text[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < text.size() && text[i + 1] >= 0xDC00 && text[i + 1] < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (char32_t(text[++i]) - 0xDC00);
        result += c;
    }
    return result;
}
}

namespace fuzzy {
static constexpr int matchScore = 16;
static constexpr int gapStart = 3;
static constexpr int gapExtend = 1;
static constexpr int consecutiveBonus = 4;
static constexpr int firstCharMultiplier = 2;
static constexpr int none = INT_MIN / 2;

static int boundaryBonus(std::u32string_view text, size_t j) {
    if (j == 0) return 10;
    char32_t prev = text[j - 1], cur = text[j];
    if (chars::isSpace(prev)) return 10;
    if (std::u32string_view(U"/\\-_.:|·—–()[],").find(prev) != std::u32string_view::npos) return 9;
    if (chars::isLower(prev) && chars::isUpper(cur)) return 7;
    if (!chars::isNumber(prev) && chars::isNumber(cur)) return 7;
    return 0;
}

static std::u32string folded(std::u32string_view text) {
    std::u32string result(text);
    for (char32_t& c : result) c = chars::fold(c);
    return result;
}

Text::Text(std::u32string_view characters) : normalized(folded(characters)), bonus(characters.size()) {
    for (size_t j = 0; j < characters.size(); j++) bonus[j] = boundaryBonus(characters, j);
}

Text Text::part(size_t from, size_t to) const {
    Text part;
    part.normalized = normalized.substr(from, to - from);
    part.bonus.assign(bonus.begin() + long(from), bonus.begin() + long(from + part.normalized.size()));
    return part;
}

bool Text::startsWord(int j) const {
    auto isInWord = [&](int i) { return chars::isLetter(normalized[i]) || chars::isNumber(normalized[i]); };
    return bonus[j] > 0 || !isInWord(j - 1) || (chars::isLetter(normalized[j]) && !chars::isUpper(normalized[j]) && !chars::isLower(normalized[j]));
}

int gapPenalty(int from, int to) { return to - from > 1 ? gapStart + gapExtend * (to - from - 2) : 0; }

std::optional<Match> match(std::u32string_view typed, const Text& text, bool startingAWord) {
    const int n = int(text.normalized.size()), m = int(typed.size());
    if (m == 0) return Match{};
    if (m > n) return std::nullopt;

    const std::u32string pattern = folded(typed);
    const std::u32string& lower = text.normalized;
    const std::vector<int>& bonus = text.bonus;
    int k = 0;
    for (char32_t c : lower) if (k < m && c == pattern[k]) k++;
    if (k < m) return std::nullopt;

    // score[i][j]: best score with pattern[i] matched at text[j]; back[i][j]: where pattern[i-1] matched.
    std::vector<std::vector<int>> score(m, std::vector<int>(n, none)), back(m, std::vector<int>(n, -1));
    for (int j = 0; j < n; j++)
        if (lower[j] == pattern[0] && (!startingAWord || bonus[j] > 0)) score[0][j] = matchScore + bonus[j] * firstCharMultiplier;
    for (int i = 1; i < m; i++) {
        // Best score[i-1][k] - gap penalty over k <= j-2, maintained as j advances.
        int gapBest = none, gapFrom = -1;
        for (int j = i; j < n; j++) {
            if (j >= 2) {
                if (gapBest != none) gapBest -= gapExtend;
                int prev = score[i - 1][j - 2];
                if (prev != none && prev - gapStart > gapBest) {
                    gapBest = prev - gapStart;
                    gapFrom = j - 2;
                }
            }
            if (lower[j] != pattern[i]) continue;
            if (score[i - 1][j - 1] != none) {
                score[i][j] = score[i - 1][j - 1] + matchScore + std::max(bonus[j], consecutiveBonus);
                back[i][j] = j - 1;
            }
            if (gapBest != none && gapBest + matchScore + bonus[j] > score[i][j]) {
                score[i][j] = gapBest + matchScore + bonus[j];
                back[i][j] = gapFrom;
            }
        }
    }

    int best = none, end = -1;
    for (int j = 0; j < n; j++)
        if (score[m - 1][j] > best) best = score[m - 1][j], end = j;
    if (end < 0) return std::nullopt;

    Match found{best, std::vector<int>(m)};
    for (int i = m - 1, j = end; i >= 0; j = back[i][j], i--) found.positions[i] = j;
    return found;
}

static std::vector<int> run(int start, int length) {
    std::vector<int> positions(length);
    for (int i = 0; i < length; i++) positions[i] = start + i;
    return positions;
}

std::optional<Match> substringMatch(std::u32string_view typed, const Text& text, const std::function<bool(int)>& allowedStart) {
    const int n = int(text.normalized.size()), m = int(typed.size());
    if (m == 0) return Match{};
    const std::u32string pattern = folded(typed);
    std::optional<Match> best;
    for (int start = 0; start + m <= n; start++) {
        if (text.normalized.compare(start, m, pattern) != 0 || !allowedStart(start)) continue;
        int score = matchScore + text.bonus[start] * firstCharMultiplier;
        for (int j = start + 1; j < start + m; j++) score += matchScore + std::max(text.bonus[j], consecutiveBonus);
        if (!best || score > best->score) best = Match{score, run(start, m)};
    }
    return best;
}

/// The fewest typos that turn `pattern` into a start of `word`, if at most `limit`, and how long that start is: of
/// equally close starts, the one nearest the pattern's length.
static std::optional<std::pair<int, int>> prefixDistance(std::u32string_view pattern, std::u32string_view word, int limit) {
    const int m = int(pattern.size()), n = std::min(int(word.size()), m + limit);
    // d[i][k]: typos between the first i characters of the pattern and k of the word, swaps of neighbours counting once.
    std::vector<std::vector<int>> d(m + 1, std::vector<int>(n + 1));
    for (int i = 0; i <= m; i++) d[i][0] = i;
    for (int k = 0; k <= n; k++) d[0][k] = k;
    for (int i = 1; i <= m; i++)
        for (int k = 1; k <= n; k++) {
            d[i][k] = std::min({d[i - 1][k] + 1, d[i][k - 1] + 1, d[i - 1][k - 1] + (pattern[i - 1] == word[k - 1] ? 0 : 1)});
            if (i > 1 && k > 1 && pattern[i - 1] == word[k - 2] && pattern[i - 2] == word[k - 1])
                d[i][k] = std::min(d[i][k], d[i - 2][k - 2] + 1);
        }
    std::optional<std::pair<int, int>> best;
    for (int k = std::max(1, m - limit); k <= n; k++) {
        if (d[m][k] > limit) continue;
        if (best && std::pair(best->first, std::abs(best->second - m)) <= std::pair(d[m][k], std::abs(k - m))) continue;
        best = {d[m][k], k};
    }
    return best;
}

std::optional<Match> typoMatch(std::u32string_view typed, const Text& text) {
    const int m = int(typed.size());
    if (m < minimumTypoTerm || m > maximumTypoTerm) return std::nullopt;
    const int limit = m >= 8 ? 2 : 1;
    const std::u32string pattern = folded(typed);
    const std::u32string& lower = text.normalized;
    const int n = int(lower.size());
    auto inWord = [&](int j) { return chars::isLetter(lower[j]) || chars::isNumber(lower[j]); };
    std::optional<Match> best;
    for (int end = 0; end < n;) {
        if (!inWord(end)) { end++; continue; }
        const int start = end;
        while (end < n && inWord(end)) end++;
        const std::u32string_view word = std::u32string_view(lower).substr(start, end - start);
        if (int(word.size()) < m - limit) continue;
        if (word[0] != pattern[0] && !(word.size() > 1 && word[0] == pattern[1] && word[1] == pattern[0])) continue;
        auto found = prefixDistance(pattern, word, limit);
        if (!found) continue;
        const int score = typoScoreBase + matchScore * (m - 3 * found->first) + text.bonus[start];
        if (!best || score > best->score) best = Match{score, run(start, found->second)};
    }
    return best;
}
}
