#include "web.h"
#include "json.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <tuple>

/// The likeliest ones have about everything that's searched for, and each costs time with every letter typed.
static constexpr size_t maxPages = 2000;

namespace web {
// MARK: Text

std::wstring fromUTF8(std::string_view text) {
    std::wstring result;
    for (size_t i = 0; i < text.size();) {
        const unsigned char first = text[i];
        const int length = first < 0x80 ? 1 : first >= 0xC2 && first < 0xE0 ? 2 : first >= 0xE0 && first < 0xF0 ? 3 : first >= 0xF0 && first < 0xF5 ? 4 : 0;
        char32_t c = length == 1 ? first : length ? first & (0x7F >> length) : 0xFFFD;
        bool isValid = length > 0 && i + size_t(length) <= text.size();
        for (int k = 1; isValid && k < length; k++) {
            const unsigned char next = text[i + size_t(k)];
            isValid = (next & 0xC0) == 0x80;
            c = c << 6 | (next & 0x3F);
        }
        i += isValid ? size_t(length) : 1;
        if (!isValid) c = 0xFFFD;
        if (sizeof(wchar_t) == 2 && c > 0xFFFF) {
            result += wchar_t(0xD800 + ((c - 0x10000) >> 10));
            result += wchar_t(0xDC00 + ((c - 0x10000) & 0x3FF));
        } else {
            result += wchar_t(c);
        }
    }
    return result;
}

std::string toUTF8(std::wstring_view text) {
    std::string result;
    for (char32_t c : chars::decode(text)) {
        if (c < 0x80) {
            result += char(c);
        } else if (c < 0x800) {
            result += {char(0xC0 | c >> 6), char(0x80 | (c & 0x3F))};
        } else if (c < 0x10000) {
            result += {char(0xE0 | c >> 12), char(0x80 | (c >> 6 & 0x3F)), char(0x80 | (c & 0x3F))};
        } else {
            result += {char(0xF0 | c >> 18), char(0x80 | (c >> 12 & 0x3F)), char(0x80 | (c >> 6 & 0x3F)), char(0x80 | (c & 0x3F))};
        }
    }
    return result;
}

static std::wstring lowered(std::wstring_view text) {
    std::wstring result(text);
    for (wchar_t& c : result) c = wchar_t(towlower(wint_t(c)));
    return result;
}

static void appendEncoded(std::wstring& text, unsigned char byte) {
    static constexpr wchar_t digits[] = L"0123456789ABCDEF";
    text += {L'%', digits[byte >> 4], digits[byte & 15]};
}

/// `text` with "%C3%BC" as "ü", or as it is if that isn't UTF-8.
static std::wstring decoded(const std::wstring& text) {
    if (text.find(L'%') == std::wstring::npos) return text;
    const std::string bytes = toUTF8(text);
    std::string result;
    auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; };
    for (size_t i = 0; i < bytes.size(); i++) {
        const int high = bytes[i] == '%' && i + 2 < bytes.size() ? digit(bytes[i + 1]) : -1, low = high >= 0 ? digit(bytes[i + 2]) : -1;
        if (low >= 0) i += 2;
        result += low >= 0 ? char(high << 4 | low) : bytes[i];
    }
    const std::wstring decoded = fromUTF8(result);
    return decoded.find(wchar_t(0xFFFD)) == std::wstring::npos ? decoded : text;
}

std::vector<std::u32string> termsOf(const std::wstring& query) {
    std::vector<std::u32string> terms(1);
    for (char32_t c : chars::decode(query)) {
        if (c >= 0x300 && c < 0x370) continue; // an accent typed after its letter, as Windows' Vietnamese keyboard does
        if (!chars::isSpace(c) && c != 0x200B) terms.back() += c; // an invisible space comes with some pasted text
        else if (!terms.back().empty()) terms.emplace_back();
    }
    if (terms.back().empty()) terms.pop_back();
    std::sort(terms.begin(), terms.end());
    terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
    return terms;
}

// MARK: Addresses

struct Parts {
    std::wstring scheme, host, port, path, rest;
    bool hasUser = false, isValid = false;
};

static Parts split(const std::wstring& url) {
    Parts parts;
    const size_t colon = url.find(L"://");
    if (colon == std::wstring::npos) return parts;
    parts.scheme = lowered(url.substr(0, colon));
    const size_t start = colon + 3, end = std::min(url.find_first_of(L"/?#", start), url.size());
    std::wstring authority = url.substr(start, end - start);
    const size_t at = authority.rfind(L'@');
    if (at != std::wstring::npos) parts.hasUser = true, authority.erase(0, at + 1);
    const size_t bracket = authority.rfind(L']'), port = authority.rfind(L':');
    parts.host = authority;
    if (port != std::wstring::npos && (bracket == std::wstring::npos || port > bracket)) {
        parts.host = authority.substr(0, port);
        parts.port = authority.substr(port + 1);
    }
    const size_t pathEnd = std::min(url.find_first_of(L"?#", end), url.size());
    parts.path = url.substr(end, pathEnd - end);
    parts.rest = url.substr(pathEnd);
    parts.isValid = !parts.host.empty() && parts.port.find_first_not_of(L"0123456789") == std::wstring::npos && parts.port.size() <= 5
        && parts.host.find_first_of(L" \"<>\\^`{|}%():,;'!$&*+=~") == std::wstring::npos;
    return parts;
}

static int length(const std::wstring& text) { return int(chars::decode(text).size()); }

std::optional<std::wstring> safeAddress(const std::wstring& url) {
    const Parts parts = split(url);
    if (!parts.isValid || (parts.scheme != L"http" && parts.scheme != L"https")) return std::nullopt;
    std::wstring result = parts.scheme + L"://" + url.substr(url.find(L"://") + 3);
    std::wstring safe;
    for (wchar_t c : result) {
        if (c > L' ' && c != 0x7F && std::wstring_view(L"\"<>\\^`{|}").find(c) == std::wstring_view::npos) safe += c;
        else appendEncoded(safe, (unsigned char)c);
    }
    return safe;
}

/// The endings the Mac app takes for an address's: the ones macOS knows, and some new ones. Not ones that are files' too, like
/// "js" and "zip".
static constexpr std::wstring_view endings =
    L" ae ai app ar at au be bg bid biz blog bo br bs ca cc ch chat cl cloud club cm cn co com cx cz de design dev"
    L" dk edu ee es eu fi fm fr fw gdn gg gl google gov gr hk hn hr hu id ie il in info io ir is it jo jp kr la lc"
    L" li link lk loan lt lu lv ly ma me ms mx my net new news nl no nz online org page ph pk pl pn pt pw ro rs ru"
    L" sa se sg sh shop si site sk so social st studio tech th tm tn to tr tt tv tw ua uk us uy va vip vn wang wiki"
    L" win xin xyz za" L" ";

static bool isEnding(const std::wstring& label) { return !label.empty() && endings.find(L" " + label + L" ") != std::wstring_view::npos; }

std::optional<std::wstring> address(const std::wstring& text) {
    for (char32_t c : chars::decode(text)) if (chars::isSpace(c)) return std::nullopt;
    const std::wstring lower = lowered(text);
    const bool hasScheme = lower.starts_with(L"http://") || lower.starts_with(L"https://");
    const std::wstring url = hasScheme ? text : L"https://" + text;
    const Parts parts = split(url);
    if (!parts.isValid || parts.hasUser) return std::nullopt;
    if (hasScheme) return safeAddress(url);
    std::vector<std::wstring> labels(1);
    for (wchar_t c : lowered(parts.host)) {
        if (c != L'.') labels.back() += c;
        else if (!labels.back().empty()) labels.emplace_back();
    }
    if (labels.back().empty()) labels.pop_back();
    auto isByte = [](const std::wstring& label) {
        return label.size() <= 3 && label.find_first_not_of(L"0123456789") == std::wstring::npos && std::stoi(label) < 256;
    };
    if ((labels.size() == 1 && labels[0] == L"localhost") || (labels.size() == 4 && std::all_of(labels.begin(), labels.end(), isByte)))
        return safeAddress(L"http://" + text);
    return labels.size() > 1 && parts.host.find(L"..") == std::wstring::npos && isEnding(labels.back()) ? safeAddress(url) : std::nullopt;
}
}

PageAddress::PageAddress(const std::wstring& url) : text(url) {
    web::Parts parts = web::split(url);
    if (parts.host.empty()) return; // about:blank, file:///…
    if (parts.host.starts_with(L"www.")) parts.host.erase(0, 4);
    domain = parts.host + (parts.port.empty() ? L"" : L":" + parts.port);
    text = parts.path == L"/" ? domain : domain + web::decoded(parts.path);
    const size_t dot = parts.host.rfind(L'.');
    if (dot == std::wstring::npos) return;
    const std::wstring ending = parts.host.substr(dot);
    for (char32_t c : chars::decode(ending)) {
        if (!chars::isLetter(c)) continue; // not the last part of an IP address
        topLevelDomainEnd = web::length(parts.host);
        topLevelDomainStart = topLevelDomainEnd - web::length(ending);
        break;
    }
}

Page::Page(std::wstring itsURL, std::wstring itsTitle, double itsScore, double visit, std::wstring itsBrowser)
    : url(std::move(itsURL)), browser(std::move(itsBrowser)), title(std::move(itsTitle)), score(itsScore), lastVisit(visit) {
    const PageAddress its(url);
    address = its.text;
    titleText = fuzzy::Text(chars::decode(title)); // empty if it hasn't one: the address is searched anyway
    addressText = fuzzy::Text(chars::decode(address));
    if (title.empty()) title = address;
    topLevelDomainStart = its.topLevelDomainStart, topLevelDomainEnd = its.topLevelDomainEnd;
    domainLength = web::length(its.domain);
}

namespace web {
// MARK: Searching

/// Letters picked from the domain, from its first one on, as in "yt" for "youtube.com".
static std::optional<fuzzy::Match> lettersOfDomain(const std::u32string& term, const Page& page) {
    const int end = page.topLevelDomainStart;
    if (term.size() < 2 || end <= 0 || chars::fold(term[0]) != page.addressText.normalized[0]) return std::nullopt;
    auto rest = fuzzy::match(std::u32string_view(term).substr(1), page.addressText.part(1, size_t(end)));
    if (!rest) return std::nullopt;
    for (int& position : rest->positions) position++;
    rest->positions.insert(rest->positions.begin(), 0);
    return rest;
}

std::vector<Match> search(const Pages& pages, const std::vector<std::u32string>& terms, size_t limit) {
    struct Found {
        double score;
        Match match;
    };
    std::vector<Found> found;
    for (const PagePtr& page : pages) {
        const fuzzy::Text& address = page->addressText;
        double score = page->score;
        Match match{page, {}, {}};
        bool isSite = true, isMatch = true;
        auto isInTopLevelDomain = [&](int start) { return start >= page->topLevelDomainStart && start < page->topLevelDomainEnd; };
        // Anywhere in the domain, but not from ".com" on, and at the start of a word after it.
        auto isInDomain = [&](int start) { return start < page->domainLength && !isInTopLevelDomain(start); };
        for (const std::u32string& term : terms) {
            auto unbroken = fuzzy::substringMatch(term, address, [&](int start) {
                return start < page->domainLength ? isInDomain(start) : address.bonus[start] > 0;
            });
            // Where it counts most, even if a capital further on ("github.com/acme/GitHub") scores a point more.
            if (unbroken && unbroken->positions[0] > 0) {
                auto better = fuzzy::substringMatch(term, address, [](int start) { return start == 0; });
                if (!better) better = fuzzy::substringMatch(term, address, isInDomain);
                if (better) unbroken = better;
            }
            if (unbroken && unbroken->positions[0] == 0) match.startsAddress = true;
            const auto inAddress = unbroken ? unbroken : lettersOfDomain(term, *page);
            const auto inTitle = fuzzy::substringMatch(term, page->titleText, [&](int start) { return page->titleText.startsWord(start); });
            if (!inAddress && !inTitle) {
                isMatch = false;
                break;
            }
            if (inTitle) match.titleHits.insert(inTitle->positions.begin(), inTitle->positions.end());
            if (inAddress) match.addressHits.insert(inAddress->positions.begin(), inAddress->positions.end());
            if (!inTitle && (!unbroken || !fuzzy::substringMatch(term, address, [&](int start) { return address.bonus[start] > 0 && !isInTopLevelDomain(start); })))
                match.isExact = false;
            // As in an address bar, the start of the address counts most, then the rest of the domain.
            const int start = inAddress ? inAddress->positions[0] : page->domainLength;
            score *= start == 0 ? 4 : start < page->domainLength ? 2 : 1;
            if (start >= page->domainLength) isSite = false;
        }
        if (!isMatch) continue;
        // The site itself before the pages on it, if that's all that was typed.
        if (isSite && int(address.normalized.size()) == page->domainLength) score *= 4;
        found.push_back({score, std::move(match)});
    }
    std::stable_sort(found.begin(), found.end(), [](const Found& a, const Found& b) {
        const bool fitsA = a.match.isExact || a.match.startsAddress, fitsB = b.match.isExact || b.match.startsAddress;
        return fitsA == fitsB ? a.score > b.score : fitsA;
    });
    std::vector<Match> matches;
    for (size_t i = 0; i < std::min(limit, found.size()); i++) matches.push_back(std::move(found[i].match));
    return matches;
}

Pages merged(const std::vector<Pages>& histories) {
    Pages all;
    for (const Pages& pages : histories) all.insert(all.end(), pages.begin(), pages.end());
    std::stable_sort(all.begin(), all.end(), [](const PagePtr& a, const PagePtr& b) { return a->score > b->score; });
    std::set<std::wstring> seen;
    std::erase_if(all, [&](const PagePtr& page) { return !seen.insert(page->url).second; });
    if (all.size() > maxPages) all.resize(maxPages);
    return all;
}

// MARK: Reading

/// What was searched for before can be searched for again, and would crowd out the pages. Opening a question to ChatGPT would ask
/// it again.
static bool isSearch(const std::wstring& url) {
    const std::wstring domain = PageAddress(url).domain;
    const Parts parts = split(url);
    return (parts.path == L"/search" && domain.starts_with(L"google."))
        || (domain == L"chatgpt.com" && parts.rest.starts_with(L"?") && parts.rest.substr(0, parts.rest.find(L'#')).find(L"q=") != std::wstring::npos);
}

std::optional<Pages> readHistory(const Sqlite& sqlite, const std::string& file, const std::wstring& browser, double now) {
    // The browser keeps it locked. "Immutable" reads it regardless, and never writes anything next to it.
    std::string path = "file:";
#ifdef _WIN32
    path += "///";
#endif
    for (char c : file) {
        if (isalnum((unsigned char)c) || strchr("/:.-_", c)) path += c;
        else if (c == '\\') path += '/';
        else path += {'%', "0123456789ABCDEF"[(unsigned char)c >> 4], "0123456789ABCDEF"[c & 15]};
    }
    constexpr int ok = 0, row = 100, done = 101, readOnly = 1, isURI = 0x40;
    struct Closing { // in this order, whatever happens
        const Sqlite& sqlite;
        void *database = nullptr, *statement = nullptr;
        ~Closing() {
            sqlite.finalize(statement);
            sqlite.close(database);
        }
    } open{sqlite};
    if (sqlite.open((path + "?mode=ro&immutable=1").c_str(), &open.database, readOnly | isURI, nullptr) != ok) return std::nullopt;

    // Times are in microseconds since 1601. The same pages Chrome suggests: typed, visited often, or just now.
    constexpr double epoch = 11'644'473'600;
    if (sqlite.prepare(open.database, "SELECT url, title, visit_count, typed_count, last_visit_time FROM urls WHERE hidden = 0 AND url LIKE 'http%' "
            "AND (typed_count > 0 OR visit_count > 3 OR last_visit_time > ?)", -1, &open.statement, nullptr) != ok
        || sqlite.bindInteger(open.statement, 1, int64_t((now - 3 * 86400 + epoch) * 1e6)) != ok) return std::nullopt;

    std::vector<Page> found;
    int status;
    while ((status = sqlite.step(open.statement)) == row) {
        auto text = [&](int column) {
            const unsigned char* bytes = sqlite.text(open.statement, column);
            return fromUTF8(bytes ? reinterpret_cast<const char*>(bytes) : "");
        };
        const auto url = safeAddress(text(0));
        if (!url || isSearch(*url)) continue;
        const double visits = double(sqlite.integer(open.statement, 2)), typed = double(sqlite.integer(open.statement, 3));
        const double lastVisit = double(sqlite.integer(open.statement, 4)) / 1e6 - epoch, days = (now - lastVisit) / 86400;
        const double recency = days < 4 ? 1 : days < 14 ? 0.7 : days < 31 ? 0.5 : days < 90 ? 0.3 : 0.1;
        std::wstring title = text(1);
        for (wchar_t& c : title) if (c < L' ') c = L' ';
        found.emplace_back(*url, std::move(title), std::sqrt(visits + 5 * typed) * recency, lastVisit, browser);
    }
    if (status != done) return std::nullopt;
    std::stable_sort(found.begin(), found.end(), [](const Page& a, const Page& b) { return a.score > b.score; });

    // Pages that would look the same, like an inbox with something different open, are listed once.
    std::map<std::wstring, std::shared_ptr<Page>> places;
    Pages pages;
    for (Page& page : found) {
        if (pages.size() >= maxPages) break;
        std::shared_ptr<Page>& first = places[page.address + L"\n" + page.title];
        if (first) {
            first->lastVisit = std::max(first->lastVisit, page.lastVisit);
            first->twins.push_back(page.url);
        } else {
            first = std::make_shared<Page>(std::move(page));
            pages.push_back(first);
        }
    }
    return pages;
}

std::string lastUsedProfile(std::string_view localState) {
    for (std::string_view profile = json::valueOf(localState, "profile"); !profile.empty(); profile = json::valueOf(profile.substr(1), "profile")) {
        const auto objects = json::objectsIn(profile);
        if (!profile.starts_with('{') || objects.empty()) continue;
        std::string_view name = json::valueOf(objects[0], "last_used");
        if (!name.starts_with('"')) continue;
        name = name.substr(1, name.find('"', 1) - 1);
        // It becomes part of a path.
        if (!name.empty() && name.find_first_of("/\\:") == std::string_view::npos && name.find("..") == std::string_view::npos) return std::string(name);
    }
    return "Default";
}

bool isRemoved(const Page& page, const std::map<std::wstring, double>& removed, const std::function<std::wstring(const std::wstring&)>& fingerprint) {
    if (removed.empty()) return false;
    auto found = removed.find(fingerprint(page.url));
    return found != removed.end() && page.lastVisit <= found->second;
}
}
