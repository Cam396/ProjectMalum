// Host test of Swift's "await commandBuffer.scheduled()" and "await commandBuffer.completed()" on the plug-in's command
// buffers, without V3D. The order is the one of Apple's own command buffer (measured on an M1 with macOS 27.4): the await
// goes on after every handler, also after one that was added later or still runs, and at once when all that is over.
//   await_test BUNDLE DEVICE_CLASS
import Foundation
import Metal

setbuf(stdout, nil)
var fails = 0
func check(_ ok: Bool, _ what: String) {
    print((ok ? "ok   " : "FAIL ") + what)
    if !ok { fails += 1 }
}

final class Log: @unchecked Sendable {
    private let lock = NSLock()
    private var words: [String] = []
    func add(_ word: String) { lock.withLock { words.append(word) } }
    var text: String { lock.withLock { words.joined(separator: " ") } }
}

struct Buffer: @unchecked Sendable { let cb: MTLCommandBuffer }

/// Awaits in a task of its own, so that an await that never ends fails the test and does not stop it.
func waiter(_ b: Buffer, _ log: Log, scheduled: Bool = false) -> DispatchSemaphore {
    let done = DispatchSemaphore(value: 0)
    Task.detached {
        if scheduled { await b.cb.scheduled() } else { await b.cb.completed() }
        log.add(scheduled ? "scheduled" : "completed(\(b.cb.status.rawValue))")
        done.signal()
    }
    return done
}
func ends(_ s: DispatchSemaphore, _ seconds: Double = 2) -> Bool { s.wait(timeout: .now() + seconds) == .success }
func settle() { usleep(60_000) } // the task has reached its await

guard CommandLine.arguments.count > 2, dlopen(CommandLine.arguments[1], RTLD_NOW) != nil,
      let deviceClass = NSClassFromString(CommandLine.arguments[2]),
      let bufferClass = NSClassFromString("MalumV3DCommandBuffer") as? NSObject.Type else { print("the bundle does not load"); exit(2) }
// no V3D to open: the device is only allocated, and never released
let device = unsafeBitCast(Unmanaged.passRetained(class_createInstance(deviceClass, 0) as AnyObject).takeUnretainedValue(), to: MTLDevice.self)
let queue = device.makeCommandQueue()!, event = device.makeSharedEvent()!
func plain() -> Buffer { Buffer(cb: unsafeBitCast(bufferClass.init(), to: MTLCommandBuffer.self)) }
func queued() -> Buffer { Buffer(cb: queue.makeCommandBuffer()!) }

do { // before the commit; the await comes back after both handlers and does not harm the command buffer
    let b = plain(), log = Log()
    b.cb.addScheduledHandler { _ in log.add("S1") }
    b.cb.addCompletedHandler { _ in _ = usleep(50_000); log.add("H1") }
    let done = waiter(b, log)
    settle()
    b.cb.addCompletedHandler { _ in log.add("H2") }
    check(log.text == "", "completed() waits for the commit (\(log.text))")
    b.cb.commit()
    check(ends(done), "completed() comes back after the commit")
    check(log.text == "S1 H1 H2 completed(4)", "after every completed handler: \(log.text)")
    check(b.cb.status == .completed && b.cb.error == nil, "an await is no error of the command buffer (status \(b.cb.status.rawValue))")
}
do { // the scheduled one is before the completed handlers
    let b = plain(), log = Log()
    b.cb.addCompletedHandler { _ in _ = usleep(300_000); log.add("H1") }
    let done = waiter(b, log, scheduled: true)
    settle()
    b.cb.addScheduledHandler { _ in log.add("S1") }
    b.cb.commit()
    check(ends(done), "scheduled() comes back after the commit")
    check(log.text == "S1 scheduled H1", "after the scheduled handlers, before a completed handler ends: \(log.text)")
}
do { // completed long ago
    let b = plain(), log = Log()
    b.cb.commit()
    b.cb.waitUntilCompleted()
    check(ends(waiter(b, log)) && ends(waiter(b, log, scheduled: true)), "both come back on a completed command buffer")
}
do { // committed, but its work waits for an event
    let b = queued(), log = Log()
    b.cb.encodeWaitForEvent(event, value: 1)
    b.cb.addCompletedHandler { _ in _ = usleep(50_000); log.add("H1") }
    b.cb.commit()
    let done = waiter(b, log), scheduled = waiter(b, log, scheduled: true)
    settle()
    check(log.text == "", "both wait while the work waits (\(log.text))")
    event.signaledValue = 1
    check(ends(done) && ends(scheduled), "both come back once the event is signalled")
    check(log.text == "scheduled H1 completed(4)", "in order: \(log.text)")
}
do { // a completed handler still runs on another thread
    let b = queued(), log = Log()
    b.cb.encodeWaitForEvent(event, value: 2)
    b.cb.addCompletedHandler { _ in log.add("starts"); _ = usleep(300_000); log.add("ends") }
    b.cb.commit()
    event.signaledValue = 2
    while log.text == "" { usleep(1000) }
    check(ends(waiter(b, log)), "completed() comes back while a handler runs")
    check(log.text == "starts ends completed(4)", "but not before it has ended: \(log.text)")
}
for late in [false, true] { // work that failed: status Error; Swift's completed() does not throw
    let b = plain(), log = Log()
    let at = ivar_getOffset(class_getInstanceVariable(bufferClass, "_rvErr")!)
    _ = strcpy((Unmanaged.passUnretained(b.cb as AnyObject).toOpaque() + at).assumingMemoryBound(to: CChar.self), "failed for the test")
    b.cb.addCompletedHandler { _ in log.add("H1") }
    if late { b.cb.commit() }
    let done = waiter(b, log), scheduled = waiter(b, log, scheduled: true)
    if !late { settle(); b.cb.commit() }
    check(ends(done) && ends(scheduled), "both come back from a command buffer with an error, \(late ? "after" : "before") the commit")
    let words = log.text.split(separator: " ").filter { $0 != "scheduled" }
    check(b.cb.status == .error && b.cb.error != nil && words == ["H1", "completed(5)"], "its error can be read then: \(log.text)")
}
do { // the commit on one thread while others begin to await
    var lost = 0
    for i in 0..<3000 where lost < 3 {
        let b = i % 2 == 0 ? plain() : queued(), log = Log()
        let waits = [waiter(b, log), waiter(b, log, scheduled: true), waiter(b, log)]
        if i % 3 == 0 { usleep(UInt32(i % 40)) }
        b.cb.commit()
        for w in waits where !ends(w) { lost += 1 }
    }
    check(lost == 0, "no await is lost next to a commit (\(lost) lost)")
}
print(fails == 0 ? "PASSED" : "FAILED: \(fails)")
exit(fails == 0 ? 0 : 1)
