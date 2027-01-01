/// fzf-style fuzzy matching: the pattern must appear as a subsequence of the text; matches at word
/// starts and consecutive runs score higher, gaps score lower. Finds the best alignment, not just the first.
enum Fuzzy {
    struct Match {
        var score: Int
        var positions: [Int]
    }

    private static let matchScore = 16
    private static let gapStart = 3
    private static let gapExtend = 1
    private static let consecutiveBonus = 4
    private static let firstCharMultiplier = 2

    /// Case- and accent-insensitive form of a character ("Ü" → "u"). Always one character in, one out,
    /// so match positions line up with the original text.
    static func normalized(_ character: Character) -> Character {
        String(character).folding(options: [.caseInsensitive, .diacriticInsensitive], locale: nil).first ?? character
    }

    /// What was typed, each word once: pasted text can repeat one a thousand times. It can also come with invisible spaces.
    static func terms(_ query: String) -> [[Character]] {
        var seen: Set<[Character]> = []
        return query.split { $0.isWhitespace || $0 == "\u{200B}" }.map { Array($0) }.filter { seen.insert($0).inserted }
    }

    /// Text prepared for matching once, for lists searched on every keystroke (a few hundred browser tabs).
    struct Text {
        let normalized: [Character]
        let bonus: [Int]

        init(_ characters: [Character]) {
            normalized = characters.map(Fuzzy.normalized)
            bonus = characters.indices.map { Fuzzy.boundaryBonus(characters, $0) }
        }

        private init(normalized: [Character], bonus: [Int]) {
            self.normalized = normalized
            self.bonus = bonus
        }

        /// Whether a word starts at `j`, also after a quote, "#" or emoji. Any letter of a script without capitals can start
        /// one: Chinese, Japanese and Thai have no spaces between words, and Korean often doesn't.
        func startsWord(_ j: Int) -> Bool {
            bonus[j] > 0 || !(normalized[j - 1].isLetter || normalized[j - 1].isNumber) || normalized[j].isLetter && !normalized[j].isCased
        }

        /// Just the characters in `range`.
        func part(_ range: Range<Int>) -> Text {
            Text(normalized: Array(normalized[range]), bonus: Array(bonus[range]))
        }
    }

    static func match(_ pattern: [Character], in text: [Character]) -> Match? {
        match(pattern, in: Text(text))
    }

    /// What `match` takes off for skipping the characters between two matched ones.
    static func gapPenalty(from: Int, to: Int) -> Int {
        to - from > 1 ? gapStart + gapExtend * (to - from - 2) : 0
    }

    /// With `startingAWord`, only matches whose first character starts a word count.
    static func match(_ pattern: [Character], in text: Text, startingAWord: Bool = false) -> Match? {
        let n = text.normalized.count, m = pattern.count
        guard m > 0 else { return Match(score: 0, positions: []) }
        guard m <= n else { return nil }

        let pattern = pattern.map(normalized)
        let lower = text.normalized
        var k = 0
        for c in lower where k < m && c == pattern[k] { k += 1 }
        guard k == m else { return nil }

        let bonus = text.bonus
        let none = Int.min / 2
        // score[i][j]: best score with pattern[i] matched at text[j]; back[i][j]: where pattern[i-1] matched.
        var score = [[Int]](repeating: [Int](repeating: none, count: n), count: m)
        var back = [[Int]](repeating: [Int](repeating: -1, count: n), count: m)

        for j in 0..<n where lower[j] == pattern[0] && (!startingAWord || bonus[j] > 0) {
            score[0][j] = matchScore + bonus[j] * firstCharMultiplier
        }
        if m > 1 {
            for i in 1..<m {
                // Best score[i-1][k] - gap penalty over k <= j-2, maintained as j advances.
                var gapBest = none, gapFrom = -1
                for j in i..<n {
                    if j >= 2 {
                        if gapBest != none { gapBest -= gapExtend }
                        let prev = score[i - 1][j - 2]
                        if prev != none, prev - gapStart > gapBest {
                            gapBest = prev - gapStart
                            gapFrom = j - 2
                        }
                    }
                    guard lower[j] == pattern[i] else { continue }
                    if score[i - 1][j - 1] != none {
                        score[i][j] = score[i - 1][j - 1] + matchScore + max(bonus[j], consecutiveBonus)
                        back[i][j] = j - 1
                    }
                    if gapBest != none, gapBest + matchScore + bonus[j] > score[i][j] {
                        score[i][j] = gapBest + matchScore + bonus[j]
                        back[i][j] = gapFrom
                    }
                }
            }
        }

        var best = none, end = -1
        for j in 0..<n where score[m - 1][j] > best {
            best = score[m - 1][j]
            end = j
        }
        guard end >= 0 else { return nil }

        var positions = [Int](repeating: 0, count: m)
        var j = end
        for i in stride(from: m - 1, through: 0, by: -1) {
            positions[i] = j
            j = back[i][j]
        }
        return Match(score: best, positions: positions)
    }

    /// Where `pattern` appears unbroken in `text`, scored the way `match` scores such a run. For text like web
    /// addresses, where a few letters scattered through a long path would match almost anything.
    /// `allowedStart` can rule out runs starting at some positions.
    static func substringMatch(_ pattern: [Character], in text: Text, allowedStart: (Int) -> Bool = { _ in true }) -> Match? {
        let n = text.normalized.count, m = pattern.count
        guard m > 0 else { return Match(score: 0, positions: []) }
        guard m <= n else { return nil }

        let pattern = pattern.map(normalized)
        var best: Match?
        for start in 0...(n - m) where text.normalized[start] == pattern[0] && allowedStart(start) {
            guard (1..<m).allSatisfy({ text.normalized[start + $0] == pattern[$0] }) else { continue }
            var score = matchScore + text.bonus[start] * firstCharMultiplier
            for j in start + 1 ..< start + m {
                score += matchScore + max(text.bonus[j], consecutiveBonus)
            }
            if score > best?.score ?? Int.min {
                best = Match(score: score, positions: Array(start ..< start + m))
            }
        }
        return best
    }

    /// Where an address part starts: after one of these.
    private static let partSeparators: Set<Character> = ["/", ":", ".", "-", "_", "?", "=", "&", "#", "+", "~", "%", ",", ";", "@"]
    /// The shortest unbroken run `partsMatch` accepts, so short queries don't pick out a letter here and there.
    private static let minimumRun = 2

    /// For text like web addresses, when `substringMatch` finds nothing: `pattern` as unbroken runs of at least two
    /// characters, each run after the first starting a new part of the text (after "/", ":", "." and the like), so
    /// "local3000" finds "localhost:3000". A run started by a jump scores less than continuing a run would, so an
    /// unbroken match usually ranks higher. `allowedStart` can rule out runs starting at some positions.
    static func partsMatch(_ pattern: [Character], in text: Text, allowedStart: (Int) -> Bool = { _ in true }) -> Match? {
        let n = text.normalized.count, m = pattern.count
        guard m >= 2 * minimumRun, m <= n else { return nil }

        let pattern = pattern.map(normalized)
        let lower = text.normalized
        var k = 0
        for c in lower where k < m && c == pattern[k] { k += 1 }
        guard k == m else { return nil }

        let partStarts = (1..<n).filter {
            partSeparators.contains(lower[$0 - 1]) && !partSeparators.contains(lower[$0]) && allowedStart($0)
        }
        typealias Found = (score: Int, positions: [Int])
        // The best way to match pattern[i...] with a run starting at text[j]. Only part starts are tried after the first
        // run, so few (i, j) come up.
        var memo: [Int: Found?] = [:]
        func best(_ i: Int, at j: Int) -> Found? {
            let key = i * n + j
            if let found = memo[key] { return found }
            var length = 0
            while i + length < m, j + length < n, lower[j + length] == pattern[i + length] { length += 1 }

            var found: Found?
            var runScore = matchScore + text.bonus[j] * (i == 0 ? firstCharMultiplier : 1)
            if length >= minimumRun {
                for run in 2...length {
                    runScore += matchScore + max(text.bonus[j + run - 1], consecutiveBonus)
                    let next = i + run
                    if next == m {
                        if runScore > found?.score ?? Int.min { found = (runScore, Array(j ..< j + run)) }
                        continue
                    }
                    for start in partStarts where start > j + run && lower[start] == pattern[next] {
                        guard let rest = best(next, at: start) else { continue }
                        let jump = matchScore + gapExtend * (start - (j + run))
                        let score = runScore + rest.score - jump
                        if score > found?.score ?? Int.min { found = (score, Array(j ..< j + run) + rest.positions) }
                    }
                }
            }
            memo[key] = found
            return found
        }

        var found: Found?
        for j in 0..<n where lower[j] == pattern[0] && allowedStart(j) {
            if let match = best(0, at: j), match.score > found?.score ?? Int.min { found = match }
        }
        return found.map { Match(score: $0.score, positions: $0.positions) }
    }

    /// The shortest term `typoMatch` tries. In shorter ones a single changed letter makes another word.
    static let minimumTypoTerm = 4
    /// The longest term the typo fallbacks try. Nobody types a longer word with a typo in it, and a long paste would
    /// otherwise cost a search per letter on every row.
    static let maximumTypoTerm = 32
    /// Added to every `typoMatch` score, so a match with a typo ranks below every match without one.
    static let typoScoreBase = -1_000_000

    /// For a term that matches nothing as typed: the start of a word in `text` that's a typo or two away, as in "cusror"
    /// for "Cursor". A typo is a wrong, missing, extra or swapped letter: one is allowed in a term of 4 to 7 letters, two
    /// from 8 on. The first letter has to be right, or swapped with the second. Words are runs of letters and digits;
    /// `allowedStart` can rule some out. Scores far below any match without typos, fewer typos higher.
    static func typoMatch(_ pattern: [Character], in text: Text, allowedStart: (Int) -> Bool = { _ in true }) -> Match? {
        let m = pattern.count
        guard m >= minimumTypoTerm, m <= maximumTypoTerm else { return nil }
        let limit = m >= 8 ? 2 : 1
        let pattern = pattern.map(normalized)
        let lower = text.normalized, n = lower.count
        var best: Match?
        var end = 0
        while end < n {
            guard lower[end].isLetter || lower[end].isNumber else { end += 1; continue }
            let start = end
            while end < n, lower[end].isLetter || lower[end].isNumber { end += 1 }
            let word = lower[start ..< end]
            guard allowedStart(start), word.count >= m - limit,
                  word.first == pattern[0] || (word.count > 1 && word.first == pattern[1] && word.dropFirst().first == pattern[0]),
                  let found = prefixDistance(pattern, Array(word), limit: limit) else { continue }
            let score = typoScoreBase + matchScore * (m - 3 * found.edits) + text.bonus[start]
            if score > best?.score ?? Int.min { best = Match(score: score, positions: Array(start ..< start + found.length)) }
        }
        return best
    }

    /// The fewest typos (as in `typoMatch`) that turn `pattern` into a start of `word`, if at most `limit`, and how long
    /// that start is: of equally close starts, the one nearest the pattern's length.
    private static func prefixDistance(_ pattern: [Character], _ word: [Character], limit: Int) -> (edits: Int, length: Int)? {
        let m = pattern.count, n = min(word.count, m + limit)
        // d[i][k]: typos between the first i characters of the pattern and of the word, swaps of neighbours counting once.
        var d = [[Int]](repeating: [Int](repeating: 0, count: n + 1), count: m + 1)
        for i in 0...m { d[i][0] = i }
        for k in 0...n { d[0][k] = k }
        for i in stride(from: 1, through: m, by: 1) {
            for k in stride(from: 1, through: n, by: 1) {
                let substitution = d[i - 1][k - 1] + (pattern[i - 1] == word[k - 1] ? 0 : 1)
                d[i][k] = min(d[i - 1][k] + 1, d[i][k - 1] + 1, substitution)
                if i > 1, k > 1, pattern[i - 1] == word[k - 2], pattern[i - 2] == word[k - 1] {
                    d[i][k] = min(d[i][k], d[i - 2][k - 2] + 1)
                }
            }
        }
        var best: (edits: Int, length: Int)?
        for k in stride(from: max(1, m - limit), through: n, by: 1) where d[m][k] <= limit {
            if let current = best, (current.edits, abs(current.length - m)) <= (d[m][k], abs(k - m)) { continue }
            best = (d[m][k], k)
        }
        return best
    }

    private static func boundaryBonus(_ text: [Character], _ j: Int) -> Int {
        guard j > 0 else { return 10 }
        let prev = text[j - 1], cur = text[j]
        if prev.isWhitespace { return 10 }
        if "/\\-_.:|·—–()[],".contains(prev) { return 9 }
        if prev.isLowercase && cur.isUppercase { return 7 }
        if !prev.isNumber && cur.isNumber { return 7 }
        return 0
    }
}
