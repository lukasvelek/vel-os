// What M49a promises, one check a line: Foundation (JSON, dates, files, processes, https), async/await, Dispatch, regular expressions
import CSum
import Dispatch
import Foundation
import FoundationNetworking
import Synchronization

struct Person: Codable, Equatable { var name: String; var born: Date; var tags: [String] }
var bad = 0
func check(_ ok: Bool, _ what: String) { print(ok ? "ok" : "BAD", what); if !ok { bad += 1 } }
let p = Person(name: "Žofie", born: Date(timeIntervalSince1970: 86400 * 365), tags: ["a", "b"])
let enc = JSONEncoder(); enc.dateEncodingStrategy = .iso8601; enc.outputFormatting = .sortedKeys
let dec = JSONDecoder(); dec.dateDecodingStrategy = .iso8601
let json = try enc.encode(p)
print(String(decoding: json, as: UTF8.self))
check(try dec.decode(Person.self, from: json) == p, "JSON there and back")
let f = DateFormatter(); f.locale = Locale(identifier: "cs_CZ"); f.timeZone = TimeZone(identifier: "UTC"); f.dateStyle = .full
print(f.string(from: p.born)); check(f.string(from: p.born).contains("ledna 1971"), "a date in Czech")
let dir = FileManager.default.temporaryDirectory.appendingPathComponent("fnd-\(getpid())")
try FileManager.default.createDirectory(at: dir.appendingPathComponent("x/y"), withIntermediateDirectories: true)
try Data(repeating: 7, count: 100_000).write(to: dir.appendingPathComponent("x/f")); try "hello\nthere".write(to: dir.appendingPathComponent("t.txt"), atomically: true, encoding: .utf8)
try FileManager.default.copyItem(at: dir.appendingPathComponent("x"), to: dir.appendingPathComponent("z"))
check(try Data(contentsOf: dir.appendingPathComponent("z/f")).count == 100_000, "copies a folder")
check(FileManager.default.enumerator(atPath: dir.path)!.allObjects.count == 7, "walks a folder")
check(try String(contentsOf: dir.appendingPathComponent("t.txt"), encoding: .utf8).split(separator: "\n").count == 2, "text file")
try FileManager.default.removeItem(at: dir); check(!FileManager.default.fileExists(atPath: dir.path), "removes a folder")
let u = URL(string: "https://vel.example:8080/a%20b?q=1&r=%C5%BE#frag")!; check(u.port == 8080 && URLComponents(url: u, resolvingAgainstBaseURL: false)!.queryItems![1].value == "ž", "URL")
check("tel 123-456".firstMatch(of: #/(\d+)-(\d+)/#)?.output.2 == "456", "Regex")
check(NSRegularExpression.escapedPattern(for: "a.b") == "a\\.b" && "x1y22".replacingOccurrences(of: "[0-9]+", with: "#", options: .regularExpression) == "x#y#", "NSRegularExpression")
let pr = Process(); pr.executableURL = URL(fileURLWithPath: "/bin/echo"); pr.arguments = ["from", "a child"]; let pipe = Pipe(); pr.standardOutput = pipe
try pr.run(); let got = pipe.fileHandleForReading.readDataToEndOfFile(); pr.waitUntilExit()
check(String(decoding: got, as: UTF8.self) == "from a child\n" && pr.terminationStatus == 0, "Process and Pipe")
var ticks = 0; let t = Timer(timeInterval: 0.02, repeats: true) { t in ticks += 1; if ticks == 3 { t.invalidate() } }
RunLoop.main.add(t, forMode: .default); RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.5)); check(ticks == 3, "Timer in a RunLoop")
let lock = NSLock(); var sum = 0; DispatchQueue.concurrentPerform(iterations: 1000) { i in lock.lock(); sum += i; lock.unlock() }; check(sum == 499500, "Dispatch and NSLock")
let g = DispatchGroup(); let q = DispatchQueue(label: "q"); var order: [Int] = []; for i in 0..<50 { q.async(group: g) { order.append(i) } }; g.wait(); check(order == Array(0..<50), "a serial queue")
check(1234567.891.formatted(.number.locale(Locale(identifier: "cs_CZ"))) == "1\u{a0}234\u{a0}567,891", "numbers in Czech")
check(ProcessInfo.processInfo.arguments.count == 2 && ProcessInfo.processInfo.activeProcessorCount == 4, "ProcessInfo: \(ProcessInfo.processInfo.arguments) \(ProcessInfo.processInfo.activeProcessorCount) \(ProcessInfo.processInfo.operatingSystemVersionString)")
actor Counter { var n = 0; func add(_ k: Int) { n += k } }
let counter = Counter()
await withTaskGroup(of: Void.self) { group in for i in 1...100 { group.addTask { await counter.add(i) } } }
let total = await counter.n
check(total == 5050, "actors and a task group")
let m = Mutex(0), a = Atomic(0)
DispatchQueue.concurrentPerform(iterations: 1000) { _ in m.withLock { $0 += 1 }; a.add(1, ordering: .relaxed) }
check(m.withLock { $0 } == 1000 && a.load(ordering: .relaxed) == 1000, "Mutex and Atomic")
check(c_sum([1, 2, 3], 3) == 6, "a C target")
let (body, response) = try await URLSession.shared.data(from: URL(string: "https://10.0.2.100/")!)
check((response as? HTTPURLResponse)?.statusCode == 200 && String(decoding: body, as: UTF8.self) == "hello over TLS\n", "URLSession over https")
print(bad == 0 ? "swift: ok" : "swift: \(bad) bad"); exit(bad == 0 ? 0 : 1)
