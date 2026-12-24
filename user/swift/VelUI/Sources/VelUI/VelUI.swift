// libvui for Swift: classes for windows, small values for widgets, and closures where C has a callback and a pointer.
//
//     let window = Window("Hello")!
//     let label = window.root.label("Not yet")
//     window.root.button("Press me") { label.set("Pressed") }
//     window.run()
//
// Everything runs on the main thread, where the event loop is. What is missing here is in the C module, re-exported below:
// Widget.raw and Window.raw are what its functions take.
@_exported import CVelUI

/// The text in the user's language (/usr/share/locale), or as it is.
public func tr(_ text: String) -> String { String(cString: vui_tr(text)) }

/// A closure as C keeps it: the window holds it, C has the bare pointer.
final class Callback<Value> {
    let body: @MainActor (Value) -> Void
    init(_ body: @escaping @MainActor (Value) -> Void) { self.body = body }
}

public struct Key: Sendable {
    public let code: Int // VUI_KEY_*
    public let character: Character? // what it types, if anything
    public let modifiers: Int32 // VUI_SHIFT | VUI_CTRL | VUI_ALT
}

@MainActor
public final class Window {
    public let raw: OpaquePointer
    private var kept: [AnyObject] = [] // the closures its widgets may still call
    private static var open: [OpaquePointer: Window] = [:] // while a window is on the screen, nothing else needs to hold it

    /// Nil if the program has no window server. A size of 0 is what the widgets need.
    public init?(_ title: String, width: Int = 0, height: Int = 0) {
        guard let raw = vui_window_new(title, Int32(width), Int32(height)) else { return nil }
        self.raw = raw
        Window.open[raw] = self
    }

    /// The vertical box that everything is in.
    public var root: Widget { Widget(raw: vui_root(raw), window: self) }

    /// The event loop, for all the program's windows, until this one closes.
    @discardableResult public func run() -> Int32 { vui_run(raw) }
    public func quit() { vui_quit(raw) }

    /// Closes a window that is not the one that runs. Its widgets are gone after.
    public func close() {
        vui_window_close(raw)
        Window.open[raw] = nil
    }

    /// The keys that no widget used.
    public func onKey(_ body: @escaping @MainActor (Key) -> Void) {
        vui_on_key(raw, { _, event, context in
            let e = event!.pointee
            let key = Key(code: Int(e.key), character: e.ch > 0 ? UnicodeScalar(UInt32(e.ch)).map(Character.init) : nil, modifiers: e.mods)
            call(context, key)
        }, keep(body))
    }

    /// Runs body every so many milliseconds, or once. The result is for vui_timer_cancel; nil if there are too many.
    @discardableResult public func timer(milliseconds: Int, repeats: Bool = false, _ body: @escaping @MainActor () -> Void) -> Int32? {
        let id = vui_timer(raw, Int32(milliseconds), repeats, { _, context in call(context, ()) }, keep { (_: Void) in body() })
        return id < 0 ? nil : id
    }

    fileprivate func keep<Value>(_ body: @escaping @MainActor (Value) -> Void) -> UnsafeMutableRawPointer {
        // shortcut: kept until the window closes, also those of widgets and timers that are gone; tie them to theirs for a
        // window that makes widgets all day
        let callback = Callback(body)
        kept.append(callback)
        return Unmanaged.passUnretained(callback).toOpaque()
    }
}

// what every C callback does. libvui calls from vui_run, which is on the main thread
private func call<Value: Sendable>(_ context: UnsafeMutableRawPointer?, _ value: Value) {
    nonisolated(unsafe) let callback = Unmanaged<Callback<Value>>.fromOpaque(context!).takeUnretainedValue()
    MainActor.assumeIsolated { callback.body(value) }
}

/// A box or a control in a window. The functions that make one add it at the end of the box they are called on.
@MainActor
public struct Widget {
    public let raw: UnsafeMutablePointer<vui_widget>
    let window: Window

    private func child(_ raw: UnsafeMutablePointer<vui_widget>?) -> Widget { Widget(raw: raw!, window: window) }
    private func action(_ body: @escaping @MainActor () -> Void) -> UnsafeMutableRawPointer { window.keep { (_: Void) in body() } }

    // boxes
    @discardableResult public func vbox(_ fill: (Widget) -> Void = { _ in }) -> Widget { let box = child(vui_vbox(raw)); fill(box); return box }
    @discardableResult public func hbox(_ fill: (Widget) -> Void = { _ in }) -> Widget { let box = child(vui_hbox(raw)); fill(box); return box }
    /// A part of the window so high that scrolls.
    @discardableResult public func scroll(height: Int, _ fill: (Widget) -> Void = { _ in }) -> Widget {
        let box = child(vui_scroll(raw, Int32(height)))
        fill(box)
        return box
    }

    // controls
    @discardableResult public func label(_ text: String) -> Label { Label(widget: child(vui_label(raw, text))) }
    @discardableResult public func button(_ text: String, _ clicked: @escaping @MainActor () -> Void) -> Widget {
        child(vui_button(raw, text, { _, context in call(context, ()) }, action(clicked)))
    }
    @discardableResult public func checkbox(_ text: String, _ on: Bool = false, _ changed: @escaping @MainActor (Bool) -> Void) -> Checkbox {
        Checkbox(widget: child(vui_checkbox(raw, text, on, { w, context in call(context, vui_checkbox_checked(w)) }, window.keep(changed))))
    }
    @discardableResult public func slider(_ range: ClosedRange<Int>, _ value: Int, _ changed: @escaping @MainActor (Int) -> Void) -> Slider {
        Slider(widget: child(vui_slider(raw, Int32(range.lowerBound), Int32(range.upperBound), Int32(value),
                                        { w, context in call(context, Int(vui_slider_value(w))) }, window.keep(changed))))
    }
    @discardableResult public func textField(columns: Int, entered: (@MainActor () -> Void)? = nil) -> TextField {
        let field = child(vui_textbox(raw, Int32(columns)))
        if let entered { vui_textbox_on_enter(field.raw, { _, context in call(context, ()) }, action(entered)) }
        return TextField(widget: field)
    }
    @discardableResult public func list(rows: Int, _ items: [String] = [], _ selected: @escaping @MainActor (Int) -> Void) -> List {
        let list = List(widget: child(vui_list(raw, Int32(rows), { w, context in call(context, Int(vui_list_selected(w))) }, window.keep(selected))))
        items.forEach { list.add($0) }
        return list
    }

    // any widget
    /// Takes the space that is left in its box.
    @discardableResult public func expand() -> Widget { vui_expand(raw); return self }
    /// The button that Enter means.
    @discardableResult public func makeDefault() -> Widget { vui_button_set_default(raw); return self }
    public var focusable: Bool {
        get { raw.pointee.flags & UInt32(VUI_FOCUSABLE) != 0 }
        nonmutating set { if newValue { raw.pointee.flags |= UInt32(VUI_FOCUSABLE) } else { raw.pointee.flags &= ~UInt32(VUI_FOCUSABLE) } }
    }
    /// What the screen reader calls it, for a control without text.
    public func name(_ name: String) { vui_name(raw, name) }
    public func tooltip(_ text: String) { vui_tooltip(raw, text) }
    public func focus() { vui_focus(raw) }
    public func remove() { vui_destroy(raw) }
}

@MainActor
public struct Label {
    public let widget: Widget
    /// libvui does not give a label's text back: keep it yourself.
    public func set(_ text: String) { vui_label_set_text(widget.raw, text) }
}

@MainActor
public struct Checkbox {
    public let widget: Widget
    public var isOn: Bool {
        get { vui_checkbox_checked(widget.raw) }
        nonmutating set { vui_checkbox_set(widget.raw, newValue) }
    }
}

@MainActor
public struct Slider {
    public let widget: Widget
    public var value: Int {
        get { Int(vui_slider_value(widget.raw)) }
        nonmutating set { vui_slider_set(widget.raw, Int32(newValue)) }
    }
}

@MainActor
public struct TextField {
    public let widget: Widget
    public var text: String {
        get { String(cString: vui_textbox_text(widget.raw)) }
        nonmutating set { vui_textbox_set_text(widget.raw, newValue) }
    }
}

@MainActor
public struct List {
    public let widget: Widget
    @discardableResult public func add(_ text: String) -> Int { Int(vui_list_add(widget.raw, text)) }
    public func clear() { vui_list_clear(widget.raw) }
    public var selected: Int? {
        get { let i = vui_list_selected(widget.raw); return i < 0 ? nil : Int(i) }
        nonmutating set { vui_list_select(widget.raw, Int32(newValue ?? -1)) }
    }
}
