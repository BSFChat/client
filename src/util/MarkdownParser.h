#pragma once

#include <QString>

class MarkdownParser {
public:
    // Convert simple markdown to HTML suitable for Qt Rich Text.
    //
    // Code spans, code blocks, [text](url) links and bare http(s) URLs are
    // cut out first and put back last, so nothing else — emphasis, #channel
    // links — ever runs inside them: `#include <x>` in a code block is not a
    // channel, and the `*` in a URL does not italicise its href.
    static QString toHtml(const QString& markdown);

    // Promote a body to HTML WITHOUT interpreting markdown: escape it, then
    // keep its hard line breaks. For the bodies markdown must not touch (an
    // m.notice or m.emote, where a bot's literal asterisks are literal), and
    // for anywhere else plain text is handed to a rich-text renderer.
    //
    // The line breaks are the point. Escaping alone was what the mention
    // renderer and the "(edited)" badge used to do, and HTML folds a newline
    // into a space — so a three-line message collapsed to one the moment
    // anything promoted it. toHtml() has always ended with the same
    // conversion; this is the other half of that pair.
    static QString plainToHtml(const QString& text);

    // plainToHtml, plus bare http(s) URLs made clickable. Still no markdown:
    // for the m.notice / m.emote bodies that keep their asterisks literal but
    // whose links should work like anybody else's.
    static QString plainToLinkedHtml(const QString& text);

    // A bare URL's end, trimmed the way prose punctuation needs: trailing
    // . , ! ? ; : are dropped, and a closing ")" or "]" only when it has no
    // opener inside the URL. The same rule as qml/js/LinkExtract.js, so the
    // link and the preview card agree on where a URL stops.
    static QString trimUrl(QString url);
};
