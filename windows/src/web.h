// What a search offers on the web, from Sources/Web.swift and BrowserHistory.swift: an address that was typed, the pages
// visited most, a Google search and a question to ChatGPT. No Windows headers, so check.cpp can run it anywhere.
#pragma once
#include "fuzzy.h"
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

/// A page's address, as it's shown and searched.
struct PageAddress {
    /// The host without "www." (and with any port).
    std::wstring domain;
    /// The domain and path.
    std::wstring text;
    /// Where the top-level domain (".com") is in `text`, in code points, or -1 if there's none.
    int topLevelDomainStart = -1, topLevelDomainEnd = -1;

    explicit PageAddress(const std::wstring& url);
};

/// A page in an attached browser's history.
struct Page {
    std::wstring url;
    /// Whose history it's in, which is where it opens.
    std::wstring browser;
    std::wstring title, address;
    /// How likely it's the one that's wanted, before anything is typed.
    double score = 0;
    /// In seconds since 1970.
    double lastVisit = 0;
    /// The addresses of the pages that look the same, which are listed as this one.
    std::vector<std::wstring> twins;

    Page(std::wstring url, std::wstring title, double score, double lastVisit = 0, std::wstring browser = L"");

    fuzzy::Text titleText, addressText;
    int domainLength = 0, topLevelDomainStart = -1, topLevelDomainEnd = -1;
};
using PagePtr = std::shared_ptr<const Page>;
using Pages = std::vector<PagePtr>;

namespace web {
/// What was typed, each word once: pasted text can repeat one a thousand times.
std::vector<std::u32string> termsOf(const std::wstring& query);

/// The page at `text`, if that's an address rather than something to search for: "youtube.com" or "localhost:3000".
std::optional<std::wstring> address(const std::wstring& text);

/// `url` if it's a web page's, with everything encoded that could end an argument of a command line. Addresses come from files
/// and from typing, and go to other programs.
std::optional<std::wstring> safeAddress(const std::wstring& url);

struct Match {
    PagePtr page;
    std::set<int> titleHits, addressHits;
    /// Whether the address starts with one of the terms, as when typing it in an address bar.
    bool startsAddress = false;
    /// Whether every term starts a word of the title or the address, rather than being somewhere in the domain.
    bool isExact = true;
};
/// The likeliest `limit` of `pages` that have every term, the ones that only have some inside their domain last.
std::vector<Match> search(const Pages& pages, const std::vector<std::u32string>& terms, size_t limit);

/// The likeliest of all browsers' pages. One that's in several opens in the browser it's visited most in.
Pages merged(const std::vector<Pages>& histories);

/// The functions of SQLite that reading a history takes.
struct Sqlite {
    int (*open)(const char*, void**, int, const char*);
    int (*prepare)(void*, const char*, int, void**, const char**);
    int (*bindInteger)(void*, int, int64_t);
    int (*step)(void*);
    const unsigned char* (*text)(void*, int);
    int64_t (*integer)(void*, int);
    int (*finalize)(void*);
    int (*close)(void*);
};
/// The pages in a Chromium browser's history `file`, or nothing if it can't be read. `file` is in UTF-8, `now` in seconds since
/// 1970.
std::optional<Pages> readHistory(const Sqlite& sqlite, const std::string& file, const std::wstring& browser, double now);

/// The folder of the profile that was used last, from a browser's "Local State", which is where pages open.
std::string lastUsedProfile(std::string_view localState);

/// Whether `page` was removed and hasn't been visited since. `removed` has when, by the fingerprint of the address.
bool isRemoved(const Page& page, const std::map<std::wstring, double>& removed, const std::function<std::wstring(const std::wstring&)>& fingerprint);

std::wstring fromUTF8(std::string_view text);
std::string toUTF8(std::wstring_view text);
}
