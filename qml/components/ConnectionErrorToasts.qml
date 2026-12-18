import QtQuick
import BSFChat

// The failures a connection reports that have no screen of their own to say
// them on, toasted. Shared by both shells: these lived in main.qml only, so
// on a phone a refused upload, a failed save, a voice error or a rejected
// notification change was silent.
//
// `toaster` is the shell's root, which provides toastError().
Item {
    id: errorToasts
    required property var toaster

    Connections {
        target: serverManager
        ignoreUnknownSignals: true
        // Voice errors from EVERY connection: the call's server is often
        // not the one being browsed, and its refusals used to go unseen.
        // Named by server when that is not the one on screen.
        function onVoiceErrorRaised(serverName, message) {
            var s = serverManager.activeServer;
            var here = s && s.serverName === serverName;
            errorToasts.toaster.toastError(here || !serverName
                ? "Voice: " + message
                : "Voice (" + serverName + "): " + message);
        }
    }

    Connections {
        target: serverManager.activeServer
        ignoreUnknownSignals: true
        function onMediaSendFailed(error) {
            errorToasts.toaster.toastError("Upload failed: " + error);
        }
        // Avatar and server-icon uploads reported their failures on
        // mediaSendFailed until they got a signal of their own, purely to
        // reach this toast. The toast is unchanged; what changed is that
        // MessageInput no longer hears them and no longer decrements its
        // in-flight count for an upload the composer never started.
        function onAvatarUploadFailed(error) {
            errorToasts.toaster.toastError("Upload failed: " + error);
        }
        // "Open this attachment" downloads the bytes and hands the local
        // file to the system, so it can fail. Silence would read as "the
        // click did nothing".
        function onMediaOpenFailed(error) {
            errorToasts.toaster.toastError("Couldn't open that file: " + error);
        }
        // The server refused a notification-level change and ServerConnection
        // has already put the local value back. The menu that made the change
        // closed on the click, so without a line here the refusal looks like
        // a click that did nothing and the user believes the channel is muted.
        function onNotifyLevelFailed(roomId, error) {
            errorToasts.toaster.toastError(
                "Couldn't change notification settings: " + error);
        }
        function onStateWriteFailed(kind, status, error) {
            // ServerSettings has its own inline banner for the cases where a
            // settings dialog is open. This is the "someone clicked Save then
            // wandered away" case — and only then: with the dialog open
            // both fired. The desktop shell publishes whether the Server
            // Settings banner is showing; Channel Settings covers that
            // banner, so the toast still speaks while it is open. A shell
            // without those properties (mobile) always toasts.
            if (errorToasts.toaster.serverSettingsShowsWriteErrors === true
                && errorToasts.toaster.channelSettingsOpen !== true)
                return;
            var msg;
            switch (kind) {
                case "role-assign":     msg = "Couldn't save role assignments"; break;
                case "server-name":     msg = "Couldn't update server name"; break;
                case "channel-override": msg = "Couldn't save channel permissions"; break;
                case "channel-settings": msg = "Couldn't update channel settings"; break;
                case "server-roles":    msg = "Couldn't save server roles"; break;
                case "screen-share":    msg = "Couldn't save the screen-share caps"; break;
                case "pin":             msg = "Couldn't pin or unpin that message"; break;
                default:                msg = "Save failed";
            }
            if (status === 403) msg += " — you don't have permission.";
            else if (error && error.length > 0) msg += " — " + error;
            errorToasts.toaster.toastError(msg);
        }
    }
}
