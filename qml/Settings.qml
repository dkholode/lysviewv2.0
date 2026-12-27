// Lysview - the settings. Each is a bit of `chosen`, in the order of view/unit.h; view/settings.c keeps them.
import QtQuick 2.0
import "Theme.js" as T

Item {
    id: page
    property int chosen: 0
    property string last: ""                      // how the last CarPlay went
    signal asked(int which, int on)
    signal leaveAsked()

    Round { objectName: "settingsBack"; x: 12; y: 20; name: "Back"; picture: "back.png"; onTapped: page.leaveAsked() }
    Text { x: 104; y: 34; text: "Settings"; color: T.text; font.pixelSize: 38 }
    Column {
        x: 12; y: 112; width: parent.width - 24; spacing: 8
        Repeater {
            model: [
                ["Sharper picture", "1.5 times finer, but heavier. After a change, connect the iPhone again."],
                ["60 pictures a second", "If the processor keeps up. After a change, connect the iPhone again."],
                ["Two pictures at once", "Uses two processor cores. From the next CarPlay on."],
                ["", ""],                        // gone, but the others keep their bits
                ["CarPlay first", "Before other programs, but not with three at once. From the next CarPlay on."],
                ["Three pictures at once", "Needs two at once. From the next CarPlay on. Off if the sound breaks."]
            ]
            Toggle {
                objectName: "setting" + index
                visible: modelData[0] !== ""
                width: parent.width; name: modelData[0]; detail: modelData[1]
                on: (page.chosen >> index & 1) === 1
                onTapped: page.asked(index, on ? 0 : 1)
            }
        }
    }
    Text { objectName: "last"; x: 40; y: 782; width: parent.width - 80; text: page.last; color: T.text2; font.pixelSize: 22; wrapMode: Text.WordWrap }
}
