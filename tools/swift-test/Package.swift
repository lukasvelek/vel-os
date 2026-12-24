// swift-tools-version:6.0
// make test-swift (M49a): built with swift build --swift-sdk velos, run on VEL OS by tools/swift-test.sh
import PackageDescription

let package = Package(
    name: "app",
    targets: [
        .target(name: "CSum"),
        .executableTarget(name: "app", dependencies: ["CSum"], swiftSettings: [.swiftLanguageMode(.v5)]),
    ])
