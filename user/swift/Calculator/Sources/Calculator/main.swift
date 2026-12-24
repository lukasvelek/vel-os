// Calculator: a display and a keypad; the keys type too (digits, + - * / ( ) . , Enter or = for the result, Backspace, Esc
// clears). Calculator --selftest checks the arithmetic (make test-swift).
import Musl
import VelUI

if CommandLine.arguments.contains("--selftest") {
    let cases = ["2+3*4": "14", "(2+3)*4": "20", "-3+10/4": "-0.5", "1/0": nil, "2*(3": nil, "0.1+0.2": "0.3", "--2": "2", "": nil, "1e3": nil]
    let wrong = cases.filter { Expression.value($0.key).map(Expression.text) != $0.value }
    print(wrong.isEmpty ? "calculator: ok" : "calculator: wrong: \(wrong.keys.sorted())")
    exit(wrong.isEmpty ? 0 : 1)
}

guard let window = Window(tr("Calculator")) else { exit(1) }
let display = window.root.label("0")
var text = ""

@MainActor func press(_ key: Character) {
    switch key {
    case "C": text = ""
    case "⌫": text = String(text.dropLast())
    case "=":
        guard let v = Expression.value(text) else {
            text = ""
            display.set(tr("Error"))
            return
        }
        text = Expression.text(v)
    default:
        if text.count < 127 { text.append(key) }
    }
    display.set(text.isEmpty ? "0" : text)
}

for row in ["C()⌫", "789/", "456*", "123-", "0.=+"] {
    window.root.hbox { box in
        for key in row {
            let button = box.button(String(key)) { press(key) }.expand()
            button.focusable = false // Enter is =, not the key last clicked
            if key == "=" { button.makeDefault() }
        }
    }
}
window.onKey { key in
    switch (key.code, key.character) {
    case (VUI_KEY_ENTER, _), (_, "="): press("=")
    case (VUI_KEY_BACKSPACE, _): press("⌫")
    case (VUI_KEY_ESC, _): press("C")
    case (_, ","): press(".")
    case (_, let c?) where "0123456789+-*/().".contains(c): press(c)
    default: break
    }
}
exit(window.run())
