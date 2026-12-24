// swift-tools-version:6.0
// VelUI (M49b): VEL OS's windows and widgets (libvui, <velos/vui.h>) for Swift programs.
// Build with the SDK of ports/swift: swift build --swift-sdk velos
import PackageDescription

let package = Package(
    name: "VelUI",
    products: [.library(name: "VelUI", targets: ["VelUI"])],
    targets: [
        .systemLibrary(name: "CVelUI", path: "Sources/CVelUI"),
        .target(name: "VelUI", dependencies: ["CVelUI"]),
    ])
