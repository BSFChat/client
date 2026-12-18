import QtQuick
import QtQuick.Layouts
import QtTest
import BSFChat
import "qrc:/qt/qml/BSFChat/qml/js/TimelineOverlay.js" as TimelineOverlay

// MessageView.qml — the shipped timeline, instantiated, filled with real rows
// out of a real MessageModel, and MEASURED.
//
// WHY THIS FILE EXISTS
//
// `theTimelineBottomAnchorsAShortHistory()` in tests/test_qml_hygiene.cpp is
// the guard this replaces, and it is the one that already let a real bug
// ship. It greps MessageView.qml for four strings:
//
//     topMargin: TimelineOverlay.bottomAnchorSlack(
//     TimelineOverlay.restingContentY(
//     !/contentY\s*=\s*originY\s*;/
//     verticalLayoutDirection: ListView.TopToBottom
//
// Every one of those can be present while the timeline renders five messages
// tucked under the header with 900pt of dead space down to the composer,
// because none of them says where a row ends up. The store screenshots did.
//
// tests/qml/tst_timelineoverlay.qml is the other half and it STAYS: it checks
// that bottomAnchorSlack() and restingContentY() compute the right numbers.
// It cannot check that MessageView's ListView is the thing that consumes
// them, because it builds a ListView of its own. That gap — "the rules are
// right, and is the shipped view wired to them?" — is exactly the gap the
// text-scrape was standing in, and it is what is measured here.
//
// So every case below asserts on a POSITION, not on a property being set:
// where the first row's top edge is, where the last row's bottom edge is,
// and whether the surface stays there when another message lands.
//
// The environment (AppSettings singleton, serverManager / appSettings /
// haptics context properties) is stubbed in tests/qml_components_test_main.cpp;
// the MessageModel behind serverManager.activeServer.messageModel is the real
// src/model/MessageModel.h. MessageView.qml, its delegates and Theme.qml are
// all the shipped files.
TestCase {
    id: tc
    name: "MessageViewReal"
    when: windowShown
    width: 600
    height: 700
    visible: true

    // A fixed frame, so every measurement below is against a viewport whose
    // size the test chose rather than whatever the runner's window happened
    // to be. MessageView fills it the way both shells mount it.
    Item {
        id: frame
        anchors.fill: parent

        MessageView {
            id: view
            anchors.fill: parent
        }
    }

    // ── helpers ──────────────────────────────────────────────────────

    function conn() {
        return serverManager.activeServer;
    }

    function descendants(item) {
        var out = [];
        if (!item || item.children === undefined)
            return out;
        for (var i = 0; i < item.children.length; ++i) {
            var c = item.children[i];
            out.push(c);
            out = out.concat(descendants(c));
        }
        return out;
    }

    // The timeline ListView, found by the one thing that cannot be true of
    // any other view in this tree: its model IS the room's MessageModel.
    //
    // Not by child index and not by type alone — MessageView also carries
    // ThreadPanel's list and ForwardDialog's, and an index would silently
    // retarget the moment anybody adds a sibling. Matching on model identity
    // means that if the timeline ever stops being driven by messageModel,
    // this returns null and every case below fails loudly rather than
    // measuring the wrong list.
    function timeline() {
        var mm = conn().messageModel;
        var d = descendants(view);
        for (var i = 0; i < d.length; ++i) {
            var it = d[i];
            if (it.contentY === undefined || it.orientation === undefined)
                continue;   // not a ListView
            if (it.model === mm)
                return it;
        }
        return null;
    }

    // Bottom edge of row `i`, expressed in VIEWPORT coordinates — which is
    // the coordinate system the user's eye is in and the only one in which
    // "the newest message sits on the composer" is a statement.
    //
    // A ListView lays rows out in CONTENT coordinates, so item.y alone says
    // nothing about where the row appears; `- contentY` is what turns it
    // into a position on screen. The shipped bug was entirely a contentY /
    // topMargin question, so measuring in content coordinates would have
    // reproduced it rather than caught it.
    function rowBottomInViewport(lv, i) {
        var it = lv.itemAtIndex(i);
        if (!it) return NaN;
        return it.y + it.height - lv.contentY;
    }

    function rowTopInViewport(lv, i) {
        var it = lv.itemAtIndex(i);
        if (!it) return NaN;
        return it.y - lv.contentY;
    }

    // Rows are asynchronous. itemAtIndex() returns null until the delegate
    // for that index is created, and delegate heights commit over one or
    // more layout passes, so every measurement below waits for the geometry
    // to settle rather than reading it on the frame the model changed.
    // #34 shipped a geometry assertion that passed under ctest and failed
    // run directly for exactly this reason.
    function waitForRows(lv, n) {
        tryVerify(function() { return lv.count === n; });
        tryVerify(function() { return lv.itemAtIndex(n - 1) !== null; });
        tryVerify(function() { return lv.contentHeight > 0; });
        waitForRendering(lv);
    }

    function init() {
        serverManager.resetForTest();
        appSettings.resetForTest();
        var lv = timeline();
        verify(lv !== null, "timeline ListView not found in MessageView");
        tryCompare(lv, "count", 0);
    }

    // ── 1. the shipped component came up ─────────────────────────────

    // Stated as a case of its own so that a failure to load surfaces as one
    // clear error rather than as every measurement below reading NaN.
    function test_a_the_real_messageview_loaded() {
        verify(view !== null);
        verify(view.toString().indexOf("MessageView") >= 0,
               "expected a MessageView instance, got " + view);
        var lv = timeline();
        verify(lv !== null);
        // It is the shipped list, in the shipped direction. The hygiene
        // guard asserts this string is in the file; this asserts the live
        // view is in that mode, which is what the top-margin arithmetic
        // below is only valid for.
        compare(lv.verticalLayoutDirection, ListView.TopToBottom);
    }

    // ── 2. the bug that shipped ──────────────────────────────────────

    // A history shorter than the viewport must sit on the BOTTOM of it.
    //
    // This is the measurement the grep could not make. With three messages
    // in a 700pt frame the rows are a couple of hundred points tall at most,
    // and the question is where those points are. Top-anchored (the bug) puts
    // row 0 at viewport y == 0 and leaves everything below it empty.
    // Bottom-anchored puts the LAST row's bottom edge on the composer.
    function test_b_a_short_history_sits_at_the_bottom() {
        var lv = timeline();
        conn().pushMessages(3);
        waitForRows(lv, 3);

        // Precondition: this case is only about the short-history state, so
        // say out loud that the content really is shorter than the viewport.
        // If a delegate ever grows enough to break that, this fails here
        // with a clear reason instead of failing an anchor assertion for a
        // reason that has nothing to do with anchoring.
        verify(lv.contentHeight < lv.height,
               "three messages no longer fit in a " + lv.height
               + "pt viewport (contentHeight " + lv.contentHeight
               + "); this case needs a shorter history or a taller frame");

        // The slack is real and it is on the view.
        tryVerify(function() {
            return Math.abs(lv.topMargin - (lv.height - lv.contentHeight)) < 1.0;
        }, 5000, "topMargin is not the bottom-anchor slack: topMargin "
                 + lv.topMargin + ", height " + lv.height
                 + ", contentHeight " + lv.contentHeight);

        // THE ASSERTION. The newest message's bottom edge is at the bottom of
        // the viewport, not a screen away from it.
        tryVerify(function() {
            return Math.abs(rowBottomInViewport(lv, lv.count - 1) - lv.height) < 1.5;
        }, 5000, "the newest row does not end at the bottom of the timeline: "
                 + "bottom " + rowBottomInViewport(lv, lv.count - 1)
                 + ", viewport height " + lv.height);

        // And the other side of the same fact, stated so a half-fix cannot
        // pass: the OLDEST row starts well down the viewport rather than
        // against the header. This is the assertion that fails on a
        // top-anchored list, and it fails by the whole height of the gap.
        var top = rowTopInViewport(lv, 0);
        verify(top > lv.height * 0.5,
               "the oldest of three messages starts at y=" + top + " in a "
               + lv.height + "pt viewport — the timeline is top-anchored and "
               + "the dead space is back");
    }

    // The regression `restingContentY()` exists for.
    //
    // `_jumpToEnd()` runs on every count change. Its old un-scrollable branch
    // assigned `contentY = originY`, which on a list carrying a top margin is
    // one whole margin ABOVE where the list rests — it pulled the rows back
    // under the header and put the gap straight back the moment anybody said
    // anything. The hygiene guard looks for the absence of the string
    // `contentY = originY;`. That is satisfied by writing the same wrong
    // number any other way; this is satisfied only by the rows staying put.
    function test_c_a_new_message_does_not_undo_the_anchor() {
        var lv = timeline();
        conn().pushMessages(3);
        waitForRows(lv, 3);
        tryVerify(function() {
            return Math.abs(rowBottomInViewport(lv, lv.count - 1) - lv.height) < 1.5;
        });

        // Somebody says something. This is the event that used to break it.
        conn().pushMessages(1);
        waitForRows(lv, 4);

        tryVerify(function() {
            return Math.abs(rowBottomInViewport(lv, lv.count - 1) - lv.height) < 1.5;
        }, 5000, "after a message arrived the newest row ends at "
                 + rowBottomInViewport(lv, lv.count - 1) + " in a "
                 + lv.height + "pt viewport — _jumpToEnd undid the anchor");

        // contentY rests where restingContentY() says it should, which for a
        // margined, un-scrollable list is originY - topMargin and NOT originY.
        tryVerify(function() {
            return Math.abs(lv.contentY
                            - TimelineOverlay.restingContentY(
                                  lv.originY, lv.topMargin,
                                  lv.contentHeight, lv.height)) < 1.0;
        }, 5000, "contentY " + lv.contentY + " is not the resting position "
                 + TimelineOverlay.restingContentY(lv.originY, lv.topMargin,
                                                   lv.contentHeight, lv.height));

        // Stated separately because it is the exact old bug: resting AT
        // originY with a non-zero margin is the broken position.
        verify(lv.topMargin > 0,
               "precondition: four messages should still be a short history");
        verify(Math.abs(lv.contentY - lv.originY) > 1.0,
               "contentY is parked at originY with a " + lv.topMargin
               + "pt top margin — that is the `contentY = originY` bug");
    }

    // The other side of the contract: the fix has to be INERT once the
    // content is taller than the viewport, because every piece of scroll
    // bookkeeping in MessageView.qml is written for that case. A margin that
    // survives into a scrollable list would put a permanent gap above the
    // history and shift every scroll position in the file.
    function test_d_a_full_history_carries_no_slack() {
        var lv = timeline();
        conn().pushMessages(60);
        waitForRows(lv, 60);

        tryVerify(function() { return lv.contentHeight > lv.height; },
                  5000, "60 messages did not overflow a " + lv.height
                        + "pt viewport (contentHeight " + lv.contentHeight + ")");
        tryVerify(function() { return lv.topMargin === 0; },
                  5000, "a scrollable timeline still carries "
                        + lv.topMargin + "pt of bottom-anchor slack");

        // And it is parked at the END of the history, which for a scrollable
        // list is the same "newest message on the composer" statement as
        // test_b makes for a short one.
        tryVerify(function() {
            return Math.abs(lv.contentY - (lv.originY + lv.contentHeight - lv.height))
                   < 2.0;
        }, 5000, "a full timeline did not open at the newest message: contentY "
                 + lv.contentY + ", end " + (lv.originY + lv.contentHeight - lv.height));
    }

    // Growing past the viewport is the transition between the two states
    // above, and it is where a wrong sign shows up: the margin has to fall to
    // zero as the content crosses the viewport height, without the rows
    // jumping.
    function test_e_the_slack_falls_away_as_the_history_grows() {
        var lv = timeline();
        conn().pushMessages(2);
        waitForRows(lv, 2);
        verify(lv.topMargin > 0, "two messages should be a short history");
        var smallSlack = lv.topMargin;

        conn().pushMessages(6);
        waitForRows(lv, 8);
        // Still short, but less slack: the margin tracks the content.
        if (lv.contentHeight < lv.height) {
            verify(lv.topMargin < smallSlack,
                   "the slack did not shrink as rows were added: "
                   + smallSlack + " → " + lv.topMargin);
            verify(lv.topMargin >= 0, "negative slack");
        }

        conn().pushMessages(80);
        waitForRows(lv, 88);
        tryVerify(function() { return lv.topMargin === 0; },
                  5000, "slack survived into a scrollable list");
        // Bottom-anchored throughout: the newest row is still on the
        // composer after the transition.
        tryVerify(function() {
            return Math.abs(rowBottomInViewport(lv, lv.count - 1) - lv.height) < 2.0;
        }, 5000, "after growing past the viewport the newest row ends at "
                 + rowBottomInViewport(lv, lv.count - 1));
    }

    // ── 3. opening a busy channel ────────────────────────────────────

    // Every point of the viewport must be covered by a row, and every such
    // row must actually be PAINTED. Returns "" or what is wrong.
    function holes(lv) {
        var edge = lv.contentY, end = lv.contentY + lv.height;
        var rows = [];
        for (var i = 0; i < lv.count; ++i) {
            var it = lv.itemAtIndex(i);
            if (it && it.y + it.height > edge + 1 && it.y < end - 1)
                rows.push({ i: i, it: it });
        }
        if (rows.length === 0) return "no rows at all in the viewport";
        var y = Math.max(edge, lv.originY);
        for (var k = 0; k < rows.length; ++k) {
            var r = rows[k];
            if (r.it.y > y + lv.spacing + 1)
                return "hole above row " + r.i + " of " + (r.it.y - y) + "px";
            if (conn().coloursIn(r.it) < 2)
                return "row " + r.i + " at " + (r.it.y - edge) + " is not painted ("
                     + rows.length + " rows in view)";
            y = r.it.y + r.it.height;
        }
        if (y < end - 2) return "hole of " + (end - y) + "px under the last row";
        return "";
    }

    // How much of the viewport is covered by rows that are painted, 0..1.
    function paintedCoverage(lv) {
        var edge = lv.contentY, end = lv.contentY + lv.height, px = 0;
        for (var i = 0; i < lv.count; ++i) {
            var it = lv.itemAtIndex(i);
            if (!it) continue;
            var top = Math.max(it.y, edge), bottom = Math.min(it.y + it.height, end);
            if (bottom > top && conn().coloursIn(it) >= 2) px += bottom - top;
        }
        return px / lv.height;
    }

    function enterRoom(id) {
        // ServerConnection::setActiveRoom's order: clear, announce, replay.
        conn().clearMessages();
        conn().activeRoomId = id;
    }

    function test_f_first_open_paints_every_row_data() {
        return [
            { tag: "cache4", cached: 4, first: 5, second: 37 },
            { tag: "cache4slow", cached: 4, first: 30, second: 120 },
            { tag: "cache4fast", cached: 4, first: 0, second: 0 },
            { tag: "cache12", cached: 12, first: 5, second: 37 },
            { tag: "cold", cached: 0, first: 5, second: 37 },
            { tag: "short4", cached: 4, short: true, first: 5, second: 37 },
            { tag: "short4slow", cached: 4, short: true, first: 30, second: 120 },
            { tag: "short4fast", cached: 4, short: true, first: 2, second: 10 }
        ];
    }
    function test_f_first_open_paints_every_row(d) {
        var lv = timeline();
        enterRoom("!busy-" + d.tag + ":x");
        if (d.cached > 0) {
            if (d.short) conn().appendShort(d.cached); else conn().appendLive(d.cached);
        }
        conn().setServerHistory(80, d.second);
        wait(d.first);
        conn().prependHistory(30);
        // Every frame from here on is one the user sees.
        var bad = "";
        for (var f = 0; f < 30 && bad === ""; ++f) {
            wait(10);
            if (lv.opacity > 0.5) {
                // Render first: a grab polishes, so the geometry read below
                // is the geometry of a frame that was actually drawn.
                conn().coloursIn(lv);
                // Mostly drawn, frame by frame. (Not gap-free: a row can
                // resolve its real height one frame after the prepend that
                // created it, and that is not what this is about. The bug
                // was a viewport with one row or none in it.)
                // 0.4, not 0.6: with Windows' font metrics the short rows
                // are shorter and the frame right after the prepend covered
                // 58% on the CI runner (release/0.0.49, 18 Dec 2026).
                var c = paintedCoverage(lv);
                if (c < 0.4)
                    bad = "frame " + f + " (count " + lv.count + "): only "
                        + Math.round(c * 100) + "% of the viewport drawn";
            }
        }
        tryVerify(function() { return lv.count >= d.cached + 30; });
        wait(900);
        console.log(d.tag, "count", lv.count, "loads", conn().loadOlderCalls(),
                    "cY", lv.contentY, "oY", lv.originY, "cH", lv.contentHeight,
                    "tm", lv.topMargin, "h", lv.height);
        compare(bad, "");
        compare(holes(lv), "");
        verify(Math.abs(rowBottomInViewport(lv, lv.count - 1) - lv.height) < 2,
               "opened " + (rowBottomInViewport(lv, lv.count - 1) - lv.height)
               + "px away from the newest message");
        compare(conn().loadOlderCalls(), 0, "opening a channel is not a scroll to the top");
    }

    // The open as ServerConnection really runs it: the cached window lands
    // synchronously, then an OPEN fill puts each /messages page in as it
    // arrives (MessageModel::absorbHistoryPage) and announces
    // olderMessagesLoaded only once, at the end.
    function test_g_open_fill_pages_paint_data() {
        return [
            { tag: "4+30+50", cached: 4, pages: [30, 50], gaps: [5, 37] },
            { tag: "4+30+50slow", cached: 4, pages: [30, 50], gaps: [30, 60] },
            { tag: "2+50+50", cached: 2, pages: [50, 50], gaps: [5, 20] },
            { tag: "8+30+50", cached: 8, pages: [30, 50], gaps: [5, 37] },
            { tag: "s4+30+50", cached: 4, short: true, pages: [30, 50], gaps: [5, 37] },
            { tag: "s4+30+50b", cached: 4, short: true, pages: [30, 50], gaps: [2, 10] },
            { tag: "s4+30+50c", cached: 4, short: true, pages: [30, 50], gaps: [16, 40] },
            { tag: "s1+30+50", cached: 1, short: true, pages: [30, 50], gaps: [5, 37] },
            { tag: "s4+30", cached: 4, short: true, pages: [30], gaps: [5] }
        ];
    }
    function test_g_open_fill_pages_paint(d) {
        var lv = timeline();
        enterRoom("!fill-" + d.tag + ":x");
        if (d.short) conn().appendShort(d.cached); else conn().appendLive(d.cached);
        conn().setLoadingHistory(true);
        var total = d.cached;
        for (var p = 0; p < d.pages.length; ++p) {
            wait(d.gaps[p]);
            conn().prependHistory(d.pages[p], false);
            total += d.pages[p];
        }
        conn().setLoadingHistory(false);
        conn().announceOlderLoaded();
        tryVerify(function() { return lv.count >= total; });
        wait(900);
        console.log(d.tag, "count", lv.count, "cY", lv.contentY, "oY", lv.originY,
                    "cH", lv.contentHeight, "tm", lv.topMargin, "h", lv.height,
                    "op", lv.opacity);
        compare(holes(lv), "");
        verify(Math.abs(rowBottomInViewport(lv, lv.count - 1) - lv.height) < 2,
               "opened " + (rowBottomInViewport(lv, lv.count - 1) - lv.height)
               + "px away from the newest message");
    }

    // ── 4. the reader's own scrolling ────────────────────────────────

    function settleAtEnd(lv) {
        tryVerify(function() {
            return lv.opacity > 0.99 && !lv.moving
                && Math.abs(rowBottomInViewport(lv, lv.count - 1) - lv.height) < 2;
        }, 5000, "never settled at the newest message");
        wait(300);
    }

    // One wheel notch up from the bottom moves less than the "near the
    // bottom" tolerance. It used to re-pin on release, and the next reflow
    // (here: a message arriving) put the reader straight back at the end.
    function test_h_one_wheel_notch_up_is_not_undone() {
        var lv = timeline();
        enterRoom("!wheel:x");
        conn().appendLive(40);
        settleAtEnd(lv);
        var endY = lv.contentY;
        mouseWheel(lv, lv.width / 2, lv.height / 2, 0, 120);
        tryVerify(function() { return !lv.moving; }, 3000);
        var y = lv.contentY;
        verify(y < endY - 1, "the notch did not move the view (" + y + " vs " + endY + ")");
        conn().appendLive(1);
        wait(500);
        verify(lv.contentY < endY,
               "a reflow pulled the reader back to the end: " + lv.contentY
               + " (was " + y + ", end " + endY + ")");
        // Wheeling back DOWN into the end band is reaching the end: that
        // re-pins, and the next message is followed.
        // Until the end is on screen, not a fixed six notches: how far a
        // notch travels depends on the platform and on how slow the build
        // is (the macOS sanitizer run of v0.0.49-rc.9 fell short once).
        for (var i = 0; i < 60; ++i) {
            mouseWheel(lv, lv.width / 2, lv.height / 2, 0, -120);
            wait(30);
            if (i >= 5 && Math.abs(rowBottomInViewport(lv, lv.count - 1) - lv.height) < 2)
                break;
        }
        tryVerify(function() { return !lv.moving; }, 3000);
        conn().appendLive(1);
        tryVerify(function() {
            return Math.abs(rowBottomInViewport(lv, lv.count - 1) - lv.height) < 2;
        }, 3000, "back at the end, a new message was not followed");
    }

    // Scrolled up to the top, a page of older messages lands above the
    // reader: the row they were reading stays where it was on screen.
    function test_i_back_pagination_keeps_the_reader_in_place() {
        var lv = timeline();
        enterRoom("!page:x");
        conn().appendLive(40);
        conn().setServerHistory(50, 700);
        settleAtEnd(lv);
        // Until the top, however far a notch travels: on the Windows runner
        // 80 notches of this left the view 700-1100 px short of it.
        for (var i = 0; i < 600 && conn().loadOlderCalls() === 0; ++i) {
            mouseWheel(lv, lv.width / 2, lv.height / 2, 0, 360);
            wait(20);
        }
        verify(conn().loadOlderCalls() > 0, "scrolling to the top never asked for more: cY "
               + lv.contentY + " oY " + lv.originY + " more " + conn().messageModel.hasMoreHistory
               + " loading " + conn().messageModel.loadingHistory + " follow " + lv.followEnd);
        tryVerify(function() { return !lv.moving; }, 3000);
        var idx = lv.indexAt(lv.width / 2, lv.contentY + lv.height / 2);
        var it = lv.itemAtIndex(idx);
        verify(it !== null);
        var eid = it.bubble.eventId, off = it.y - lv.contentY;
        var before = lv.count;
        tryVerify(function() { return lv.count > before; }, 3000, "the page never landed");
        wait(300);
        var now = conn().messageModel.indexForEventId(eid);
        var it2 = lv.itemAtIndex(now);
        verify(it2 !== null, "the row being read is no longer laid out");
        verify(Math.abs((it2.y - lv.contentY) - off) < 2,
               "the row being read moved from " + off + " to " + (it2.y - lv.contentY));
    }
}
