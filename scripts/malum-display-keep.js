// JavaScript for Automation: has WindowServer save the Underscan slider of System Settings > Displays again after it saved 100 %.
//
// macOS applies the saved value to the display at boot. At login, and whenever it goes back to a saved arrangement, it
// saves the whole configuration, and there the display counts as "Off": the picture is right, but the next start has lost
// it. launchd runs this when the file changes (scripts/malum-display-keep.sh). It compares the value in use with the
// saved one and sets the value in use again if they differ. It keeps no value of its own. See docs/OVERSCAN.md.

// displays: [{ id, uuid, live }], saved: { uuid: factor }. The ones to set again.
function toSaveAgain(displays, saved) {
    return displays.filter(function (d) {
        // 0.75 is the slider's smallest picture; at 1 there is nothing that could get lost.
        if (!(d.live >= 0.749 && d.live < 0.999)) return false;
        var kept = saved[d.uuid];
        return !(typeof kept === "number" && Math.abs(kept - d.live) < 0.001);
    });
}

function run() {
    ObjC.import("Foundation");
    ObjC.import("CoreGraphics");
    ObjC.bindFunction("SLSDisplayGetUnderscan", ["int", ["unsigned int", "float *"]]);
    ObjC.bindFunction("SLSDisplaySetUnderscan", ["int", ["unsigned int", "float"]]);
    ObjC.bindFunction("CGDisplayCreateUUIDFromDisplayID", ["id", ["unsigned int"]]);
    ObjC.bindFunction("CFUUIDCreateString", ["id", ["void *", "id"]]);
    ObjC.bindFunction("CFPreferencesCopyValue", ["id", ["id", "id", "id", "id"]]);

    var ids = Ref(), count = Ref(), displays = [];
    if ($.CGGetOnlineDisplayList(8, ids, count) !== 0) return "no display list";
    for (var i = 0; i < count[0]; i++) {
        var live = Ref();
        if ($.SLSDisplayGetUnderscan(ids[i], live) !== 0) continue;
        var uuid = $.CGDisplayCreateUUIDFromDisplayID(ids[i]);
        displays.push({ id: ids[i], uuid: ObjC.unwrap($.CFUUIDCreateString(null, uuid)), live: live[0] });
    }
    var sets = ObjC.deepUnwrap($.CFPreferencesCopyValue("DisplayAnyUserSets", "com.apple.windowserver.displays",
        "kCFPreferencesAnyUser", "kCFPreferencesCurrentHost")) || {};
    var again = toSaveAgain(displays, sets.Underscan || {});
    again.forEach(function (d) { $.SLSDisplaySetUnderscan(d.id, d.live); });
    return displays.length + " display(s), saved again: " + again.length;
}
