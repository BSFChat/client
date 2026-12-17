import QtQuick
import QtQuick.Controls
import BSFChat

// A ToolTip whose text is never interpreted as markup (C2-4).
//
// ToolTip has no textFormat; the style's contentItem is a plain AutoText
// Text, so a tooltip showing anything a user or server chose (an emoji name
// from a custom pack, a server's voice privacy detail) turns `<img src=…>`
// into a remote fetch. PlainText, and drawn in the app's theme: the Basic
// style's own box is white in the dark theme.
ToolTip {
    id: control
    contentItem: Text {
        text: control.text
        textFormat: Text.PlainText
        font.family: Theme.fontSans
        font.pixelSize: Theme.fontSize.sm
        wrapMode: Text.Wrap
        color: Theme.fg0
    }
    background: Rectangle {
        color: Theme.bg3
        border.color: Theme.line
        border.width: 1
        radius: Theme.r1
    }
}
