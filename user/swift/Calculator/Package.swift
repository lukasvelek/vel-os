// swift-tools-version:6.0
// The calculator (user/calc.c) in Swift, over VelUI (M49b)
import PackageDescription

let package = Package(
    name: "Calculator",
    dependencies: [.package(path: "../VelUI")],
    targets: [.executableTarget(name: "Calculator", dependencies: ["VelUI"])])
