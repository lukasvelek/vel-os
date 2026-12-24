import Musl

/// expr = term {(+|-) term}, term = factor {(*|/) factor}, factor = [-] (number | "(" expr ")"), in doubles
struct Expression {
    struct Mistake: Error {}
    private var rest: Substring

    /// The text's value, or nil for a mistake or a division by zero.
    static func value(_ text: String) -> Double? {
        var e = Expression(rest: Substring(text.filter { $0 != " " }))
        guard let v = try? e.sum(), e.rest.isEmpty, v.isFinite else { return nil }
        return v
    }

    /// As the display shows it: 12 digits, without a tail of zeros.
    static func text(_ value: Double) -> String {
        var buffer = [CChar](repeating: 0, count: 40)
        _ = withVaList([value]) { vsnprintf(&buffer, buffer.count, "%.12g", $0) }
        return buffer.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
    }

    private mutating func take(_ wanted: String) -> Character? {
        guard let c = rest.first, wanted.contains(c) else { return nil }
        return rest.removeFirst()
    }

    private mutating func sum() throws -> Double {
        var v = try product()
        while let op = take("+-") { v = op == "+" ? v + (try product()) : v - (try product()) }
        return v
    }

    private mutating func product() throws -> Double {
        var v = try factor()
        while let op = take("*/") { v = op == "*" ? v * (try factor()) : v / (try factor()) }
        return v
    }

    private mutating func factor() throws -> Double {
        if take("-") != nil { return -(try factor()) }
        if take("(") != nil {
            let v = try sum()
            guard take(")") != nil else { throw Mistake() }
            return v
        }
        let digits = rest.prefix { $0.isASCII && ($0.isNumber || $0 == ".") }
        guard let v = Double(digits) else { throw Mistake() }
        rest = rest.dropFirst(digits.count)
        return v
    }
}
