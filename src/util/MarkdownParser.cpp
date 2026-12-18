#include "util/MarkdownParser.h"

#include <QRegularExpression>
#include <QStringList>

#include <functional>

namespace {

// Everything that must not be re-interpreted — code, links, URLs — is rendered
// first and parked in a stash, leaving a placeholder token in the text. The
// token is made of noncharacters (U+FDD0/U+FDD1) that the input is scrubbed of
// beforehand, so no message can forge one, and none of them is a word, space,
// '*', '#' or '<' character, so the later rules cannot match across or inside
// one. The stash is put back at the very end.
//
// The old renderer ran every rule over the whole escaped text in sequence:
// `#include <x>` inside a code block became a channel link, `*` in a URL
// italicised part of an href, and a link inside backticks was still a link.
constexpr char16_t kOpen = 0xFDD0;
constexpr char16_t kClose = 0xFDD1;

constexpr auto kLinkStyle = "color:#5865f2; text-decoration:none;";

class Stash {
public:
    QString hold(const QString& html)
    {
        m_items.append(html);
        return QChar(kOpen) + QString::number(m_items.size() - 1) + QChar(kClose);
    }
    // Later items can contain earlier tokens (a code span in a link's text),
    // so newest first.
    QString restore(QString text) const
    {
        for (qsizetype i = m_items.size() - 1; i >= 0; --i) {
            text.replace(QChar(kOpen) + QString::number(i) + QChar(kClose), m_items[i]);
        }
        return text;
    }

private:
    QStringList m_items;
};

QString scrub(const QString& text)
{
    QString out = text;
    out.replace(QChar(kOpen), QChar(0xFFFD));
    out.replace(QChar(kClose), QChar(0xFFFD));
    return out;
}

// Rebuild `text`, handing each match of `re` to `fn` for its replacement.
QString replaceEach(const QString& text, const QRegularExpression& re,
                    const std::function<QString(const QRegularExpressionMatch&)>& fn)
{
    QString out;
    qsizetype last = 0;
    auto it = re.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        out += QStringView(text).mid(last, m.capturedStart() - last);
        out += fn(m);
        last = m.capturedEnd();
    }
    if (last == 0) return text;
    out += QStringView(text).mid(last);
    return out;
}

QString anchor(const QString& href, const QString& labelHtml)
{
    return QStringLiteral("<a href=\"") + href.toHtmlEscaped() + QStringLiteral("\" style=\"")
           + QLatin1String(kLinkStyle) + QStringLiteral("\">") + labelHtml
           + QStringLiteral("</a>");
}

// Bare http(s) URLs in RAW text become stashed anchors. Raw, not escaped: in
// escaped text "<https://x>" reads as "https://x&gt;", and the URL would
// swallow the entity.
QString stashBareUrls(const QString& text, Stash& stash)
{
    static const QRegularExpression re(
        QStringLiteral("(?<![\\w/@.])https?://[^\\s<>\"'\\x{FDD0}\\x{FDD1}]+"),
        QRegularExpression::CaseInsensitiveOption
            | QRegularExpression::UseUnicodePropertiesOption);
    static const QRegularExpression hasHost(QStringLiteral("^https?://[^/?#]+"),
                                            QRegularExpression::CaseInsensitiveOption);
    return replaceEach(text, re, [&stash](const QRegularExpressionMatch& m) {
        const QString whole = m.captured(0);
        const QString url = MarkdownParser::trimUrl(whole);
        if (!hasHost.match(url).hasMatch()) return whole;
        return stash.hold(anchor(url, url.toHtmlEscaped())) + whole.mid(url.size());
    });
}

bool looksLikeNumberOrColour(const QString& name)
{
    bool allDigits = true;
    bool allHex = true;
    for (const QChar c : name) {
        if (!c.isDigit()) allDigits = false;
        const char16_t u = c.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F')))
            allHex = false;
    }
    // "#12" is an issue number and "#fff" / "#5865f2" a colour, not channels.
    // A run of hex LETTERS is only a colour when it repeats one letter
    // ("#fff", "#aaaaaa"): "#bad", "#ace" and "#decade" are words, and plausible
    // channel names, so they still link.
    if (allDigits) return true;
    if (!allHex || (name.size() != 3 && name.size() != 6)) return false;
    bool hasDigit = false;
    bool oneChar = true;
    for (const QChar c : name) {
        if (c.isDigit()) hasDigit = true;
        if (c.toLower() != name.at(0).toLower()) oneChar = false;
    }
    return hasDigit || oneChar;
}

} // namespace

QString MarkdownParser::trimUrl(QString u)
{
    bool changed = true;
    while (changed && !u.isEmpty()) {
        changed = false;
        const QChar last = u.back();
        if (QStringView(u".,!?;:").contains(last)) {
            u.chop(1);
            changed = true;
        } else if (last == QLatin1Char(')') && u.count(QLatin1Char(')')) > u.count(QLatin1Char('('))) {
            u.chop(1);
            changed = true;
        } else if (last == QLatin1Char(']') && u.count(QLatin1Char(']')) > u.count(QLatin1Char('['))) {
            u.chop(1);
            changed = true;
        }
    }
    return u;
}

QString MarkdownParser::toHtml(const QString& markdown)
{
    Stash stash;
    QString text = scrub(markdown);

    // 1. Fenced code blocks.
    static const QRegularExpression fenced(QStringLiteral("```(?:[a-zA-Z]*\\n)?([\\s\\S]*?)```"));
    text = replaceEach(text, fenced, [&stash](const QRegularExpressionMatch& m) {
        return stash.hold(QStringLiteral(
                   "<pre style=\"background-color:#1e1f22; padding:8px 12px; border-radius:4px; "
                   "font-family:monospace; margin:4px 0;\"><code>")
               + m.captured(1).toHtmlEscaped() + QStringLiteral("</code></pre>"));
    });

    // 2. Inline code.
    static const QRegularExpression inlineCode(QStringLiteral("`([^`]+)`"));
    text = replaceEach(text, inlineCode, [&stash](const QRegularExpressionMatch& m) {
        return stash.hold(QStringLiteral(
                   "<code style=\"background-color:#1e1f22; padding:2px 6px; border-radius:3px; "
                   "font-family:monospace;\">")
               + m.captured(1).toHtmlEscaped() + QStringLiteral("</code>"));
    });

    // 3. [text](url). The URL may hold one level of balanced parentheses
    // (Wikipedia's Foo_(bar)) and no whitespace or placeholder; its text is
    // literal apart from any code span already stashed inside it.
    static const QRegularExpression link(QStringLiteral(
        "\\[([^\\]\\n]+)\\]\\(((?:[^()\\s\\x{FDD0}\\x{FDD1}]|\\([^()\\s\\x{FDD0}\\x{FDD1}]*\\))+)\\)"));
    text = replaceEach(text, link, [&stash](const QRegularExpressionMatch& m) {
        return stash.hold(anchor(m.captured(2), m.captured(1).toHtmlEscaped()));
    });

    // 4. Bare URLs.
    text = stashBareUrls(text, stash);

    // Everything left is prose: escape it, then apply the inline rules.
    text = text.toHtmlEscaped();

    // ||spoiler||, the composer's spoiler syntax (Discord's). Emitted as
    // exactly the span HtmlSanitizer keeps, so hideSpoilers finds it.
    static const QRegularExpression spoiler(QStringLiteral("\\|\\|(?!\\s)(.+?)(?<!\\s)\\|\\|"));
    text.replace(spoiler, QStringLiteral("<span data-mx-spoiler>\\1</span>"));

    static const QRegularExpression bold(QStringLiteral("\\*\\*(?!\\s)(.+?)(?<!\\s)\\*\\*"));
    text.replace(bold, QStringLiteral("<b>\\1</b>"));

    static const QRegularExpression underline(
        QStringLiteral("(?<!\\w)__(?![\\s_])(.+?)(?<![\\s_])__(?!\\w)"),
        QRegularExpression::UseUnicodePropertiesOption);
    text.replace(underline, QStringLiteral("<u>\\1</u>"));

    // *italic*: the opening '*' may not follow a word character or be followed
    // by a space, and the closing one the reverse. That is what keeps
    // "2*3*4", "use *.cpp and *.h" and "int *a, *b;" literal.
    static const QRegularExpression italic(
        QStringLiteral("(?<![\\w*])\\*(?![\\s*])(.+?)(?<![\\s*])\\*(?![\\w*])"),
        QRegularExpression::UseUnicodePropertiesOption);
    text.replace(italic, QStringLiteral("<i>\\1</i>"));

    static const QRegularExpression strike(QStringLiteral("~~(?!\\s)(.+?)(?<!\\s)~~"));
    text.replace(strike, QStringLiteral("<s>\\1</s>"));

    // #channel: preceded by start, whitespace or a few delimiters; the name is
    // letters (any script), digits, '-' and '_', and must end on a word
    // boundary so "#général" is not cut at the "é".
    static const QRegularExpression channel(
        QStringLiteral("(^|[\\s>(\"',.!?])#([\\p{L}\\p{N}][\\p{L}\\p{N}\\p{M}_-]{0,63})"
                       "(?![\\p{L}\\p{N}\\p{M}_-])"),
        QRegularExpression::UseUnicodePropertiesOption);
    text = replaceEach(text, channel, [](const QRegularExpressionMatch& m) {
        const QString name = m.captured(2);
        if (looksLikeNumberOrColour(name)) return m.captured(0);
        return m.captured(1) + QStringLiteral("<a href=\"bsfchat://channel/") + name
               + QStringLiteral("\" style=\"color:#5865f2; text-decoration:none; "
                                "font-weight:bold;\">#")
               + name + QStringLiteral("</a>");
    });

    static const QRegularExpression quote(QStringLiteral("(?:^|\\n)&gt; (.+)"));
    text.replace(quote,
        QStringLiteral("<blockquote style=\"border-left:3px solid #4e5058; padding-left:8px; "
                       "margin:4px 0; color:#b5bac1;\">\\1</blockquote>"));

    text = stash.restore(text);
    text.replace(QLatin1Char('\n'), QStringLiteral("<br>"));
    return text;
}

QString MarkdownParser::plainToHtml(const QString& text)
{
    QString result = text.toHtmlEscaped();
    result.replace('\n', "<br>");
    return result;
}

QString MarkdownParser::plainToLinkedHtml(const QString& text)
{
    Stash stash;
    QString result = stashBareUrls(scrub(text), stash).toHtmlEscaped();
    result = stash.restore(result);
    result.replace('\n', "<br>");
    return result;
}
