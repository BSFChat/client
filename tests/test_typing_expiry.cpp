// "X is typing..." must not outlive the typing (util/TypingExpiry.h).
//
// Servers before the empty-list fix never send an empty typing list: a room
// just drops out of the response once nobody in it is typing, and the client
// only ever cleared on an empty list, so the indicator stayed up for good.

#include <QtTest/QtTest>

#include "util/TypingExpiry.h"

using namespace bsfchat::client;

class TestTypingExpiry : public QObject {
    Q_OBJECT

private slots:
    void anEmptySnapshotClearsAtOnce()
    {
        TypingSets typing;
        TypingSeen seen;
        QVERIFY(noteTyping(typing, seen, "!r", {"@a"}, 1000));
        QVERIFY(noteTyping(typing, seen, "!r", {}, 2000));
        QVERIFY(typing.isEmpty());
        QVERIFY(seen.isEmpty());
    }

    void aRepeatedSnapshotIsNotAChangeButRefreshesTheClock()
    {
        TypingSets typing;
        TypingSeen seen;
        QVERIFY(noteTyping(typing, seen, "!r", {"@a"}, 1000));
        QVERIFY(!noteTyping(typing, seen, "!r", {"@a"}, 1000 + kTypingExpiryMs - 1));
        // Still typing: re-reported just now, so not expired.
        QVERIFY(!expireTyping(typing, seen, 1000 + kTypingExpiryMs + 10));
        QCOMPARE(typing.value("!r"), QStringList({"@a"}));
    }

    void aUserNobodyReportsAgainExpires()
    {
        TypingSets typing;
        TypingSeen seen;
        noteTyping(typing, seen, "!r", {"@a", "@b"}, 1000);
        noteTyping(typing, seen, "!s", {"@c"}, 1000);
        // @b keeps typing in !r; @a and @c never get an empty list.
        noteTyping(typing, seen, "!r", {"@a", "@b"}, 1000);
        seen["!r"]["@b"] = 20000;
        QVERIFY(!expireTyping(typing, seen, 1000 + kTypingExpiryMs - 1));
        QVERIFY(expireTyping(typing, seen, 1000 + kTypingExpiryMs));
        QCOMPARE(typing.value("!r"), QStringList({"@b"}));
        QVERIFY(!typing.contains("!s"));
        QVERIFY(expireTyping(typing, seen, 20000 + kTypingExpiryMs));
        QVERIFY(typing.isEmpty());
    }
};

QTEST_APPLESS_MAIN(TestTypingExpiry)
#include "test_typing_expiry.moc"
