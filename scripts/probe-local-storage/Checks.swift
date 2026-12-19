// SPDX-License-Identifier: MIT
import Foundation

@main
struct CheckTests {
    static func main() {
        func check(_ add: Int32, _ read: Int32, _ match: Bool, _ remove: Int32,
                   _ success: Bool, _ leftover: Bool) {
            var calls: [String] = []
            let r = runTrial(insert: {
                calls.append("insert")
                return add
            }, read: {
                calls.append("read")
                return ReadResult(status: read, matches: match)
            }, remove: {
                calls.append("remove")
                return remove
            })
            precondition(calls == (add == 0 ? ["insert", "read", "remove"] : ["insert"]))
            precondition(r.add == add && r.ok == success && r.leftMarker == leftover)
            precondition(r.read == (add == 0 ? read : nil))
            precondition(r.matched == (add == 0 && read == 0 ? match : nil))
            precondition(r.remove == (add == 0 ? remove : nil))
        }
        check(0, 0, true, 0, true, false)
        check(-25299, 0, true, 0, false, false)
        check(-25293, 0, true, 0, false, false)
        check(0, -25308, false, 0, false, false)
        check(0, 0, false, 0, false, false)
        check(0, 0, true, -25293, false, true)
        print("Six local storage result and cleanup checks passed.")
    }
}
