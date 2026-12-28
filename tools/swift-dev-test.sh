#!/bin/sh
# make test-swift-dev (M49b): VEL OS with a larger disk installs the package swift-dev with vpkg, makes an app with swiftapp, builds it, gets an
# error with its place in the file, and runs a program with a dependency from git.
# usage: swift-dev-test.sh <disk image> <OVMF.fd> <the repository's key> <the package's directory>
set -eu
name=swift-dev port=7966 mb=4096
. tools/package-vm.sh

timeout 2200 ssh $opts -p $port user@127.0.0.1 dash > "$dir/out" 2>&1 <<'END' || { cat "$dir/out"; fail "a command failed"; }
set -e
export HOME=/home/user
cd
echo user | sudo vpkg install swift-dev
swiftapp new Probe
cd Probe
swiftapp build
echo 'let wrong: Int = "text"' >> Sources/Probe/main.swift
if swiftapp build > errors 2>&1; then echo "a wrong program was built"; exit 1; fi
grep -m 1 'Sources/Probe/main.swift:[0-9]*:18: error:' errors
# a program without a window, with a package from git
cd
mkdir -p Dep/Sources/Dep Dep/Plugins/Nothing # the plugin is compiled for Linux and with Foundation
printf '// swift-tools-version:6.0\nimport PackageDescription\nlet package = Package(name: "Dep", products: [.library(name: "Dep", targets: ["Dep"]), .plugin(name: "Nothing", targets: ["Nothing"])], targets: [.target(name: "Dep"),\n    .plugin(name: "Nothing", capability: .command(intent: .custom(verb: "nothing", description: "Does nothing")))])\n' > Dep/Package.swift
echo 'public func join(_ words: [String]) -> String { words.joined(separator: "-") }' > Dep/Sources/Dep/Dep.swift
printf 'import Foundation\nimport PackagePlugin\n@main struct Nothing: CommandPlugin {\n    func performCommand(context: PluginContext, arguments: [String]) async throws {}\n}\n' > Dep/Plugins/Nothing/Nothing.swift
(cd Dep && git init -q && git add . && git -c user.name=test -c user.email=test@example.com commit -q -m first && git tag 1.0.0)
swiftapp new Tool
cd Tool
printf '// swift-tools-version:6.0\nimport PackageDescription\nlet package = Package(name: "Tool", dependencies: [.package(url: "file:///home/user/Dep", from: "1.0.0")],\n    targets: [.executableTarget(name: "Tool", dependencies: ["Dep"])])\n' > Package.swift
printf 'import Dep\nimport Foundation\nprint(join(["a", "package", "from", "git"]), CommandLine.arguments.dropFirst().joined(), String(format: "%%.2f", 1.5))\n' > Sources/Tool/main.swift
swiftapp run now
swiftapp install
ls "$HOME/Applications/Tool.app/bin/Tool" "$HOME/Applications/Tool.app/Info"
cd
echo user | sudo vpkg remove swift-dev
[ ! -e /compat/linux/opt ] && [ ! -e /usr/bin/swiftapp ] && echo "all of it is gone"
END
cat "$dir/out"
for want in '^Built Probe.app' 'main.swift:[0-9]*:18: error:' 'Compiling plugin Nothing' '^a-package-from-git now 1.50' 'Applications/Tool.app/bin/Tool' '^all of it is gone'; do
	grep -q "$want" "$dir/out" || fail "no $want"
done
grep -aE 'KERNEL PANIC|init killed' "$log" && fail "something died"
echo "make test-swift-dev: passed"
