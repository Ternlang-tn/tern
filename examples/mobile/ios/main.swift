// Swift calling a Tern library (examples/embed/lib.tn) on iOS. In an app, add the .a and
// the .h to the Xcode target and put `#include "stats.h"` in the bridging header; the calls
// look exactly like this.
import Foundation

func describeNumbers(_ csv: String) -> String {
    guard let p = describe(csv) else { return "" }
    defer { tern_free(p) }
    return String(cString: p)
}

print("describe:", describeNumbers("3, 1, 4, 1, 5, 9, 2, 6"))
print("sum_csv:", sum_csv("10, 20, 12"))
print("squares_total(1000):", squares_total(1000))

// Tern runs on whatever thread calls it (Grand Central Dispatch threads here)
let group = DispatchGroup()
var totals = [Int64](repeating: 0, count: 4)
let lock = NSLock()
for t in 0..<4 {
    DispatchQueue.global().async(group: group) {
        var s: Int64 = 0
        for _ in 0..<500 { s += sum_csv("1,2,3,\(t)") }
        lock.lock(); totals[t] = s; lock.unlock()
    }
}
group.wait()
print("from 4 GCD threads:", totals)

let v = nth("5,6,7", 10)
print("nth(10) =", v, "error:", tern_last_error().map { String(cString: $0) } ?? "none")
