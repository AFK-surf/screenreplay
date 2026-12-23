import Foundation

// The exact store is compiled in this SwiftPM executable. Supply the disk
// reading at its existing AtomicFile boundary so threshold cases are repeatable.
enum AtomicFile {
  nonisolated(unsafe) static var available: Int64 = -1
  static func diskFreeBytes(at path: String) -> Int64 { available }
}

struct Fixture: Decodable {
  let name: String
  let root: String
  let folders: [String]
  let mode: String
  let before: String
  let free: Int64
  let max: Int64
  let vanish: String?
  let repeatCount: Int

  enum CodingKeys: String, CodingKey {
    case name, root, folders, mode, before, free, max, vanish
    case repeatCount = "repeat"
  }
}

func run(_ c: Fixture) throws -> [String: Any] {
  let stores = c.folders.map { SegmentStore(folder: c.root + "/" + $0) }
  if let vanished = c.vanish {
    let segment = stores.flatMap { $0.list() }.first { $0.stem == vanished }!
    try FileManager.default.removeItem(atPath: segment.path)
  }
  let cutoff = SegmentStore.parseISO8601UTC(c.before)!
  let scanStart = DispatchTime.now().uptimeNanoseconds
  let initial = stores.flatMap { $0.list() }
  let coldScan = elapsed(scanStart)

  if c.mode == "bench" {
    let warmScanStart = DispatchTime.now().uptimeNanoseconds
    for _ in 0..<c.repeatCount {
      if stores.flatMap({ $0.list() }).count != initial.count { fatalError("warm scan count") }
    }
    let warmScan = elapsed(warmScanStart) / Double(c.repeatCount)
    func plan() -> [(String, Int)] {
      var selected: [(String, Int)] = []
      for (index, segment) in initial.enumerated() where segment.endUtc < cutoff {
        selected.append(("a", index))
      }
      return selected
    }
    let coldPlanStart = DispatchTime.now().uptimeNanoseconds
    let count = plan().count
    let coldPlan = elapsed(coldPlanStart)
    let warmPlanStart = DispatchTime.now().uptimeNanoseconds
    for _ in 0..<c.repeatCount {
      if plan().count != count { fatalError("warm plan count") }
    }
    return ["name": c.name, "count": initial.count, "planned": count,
      "coldScan": coldScan, "warmScan": warmScan, "coldPlan": coldPlan,
      "warmPlan": elapsed(warmPlanStart) / Double(c.repeatCount)]
  }

  var deleted = 0
  var tight = false
  switch c.mode {
  case "expire":
    deleted = stores.reduce(0) { $0 + $1.prune(before: cutoff) }
  case "limit":
    AtomicFile.available = c.free
    (deleted, tight) = stores[0].pruneToLimits(maxBytes: c.max)
  case "scan":
    stores.forEach { $0.deleteUnfinished() }
  default:
    fatalError(c.mode)
  }

  let rows = initial.map { segment -> [String: Any] in
    let folder = URL(fileURLWithPath: segment.path).deletingLastPathComponent().lastPathComponent
    return ["directory": folder, "id": segment.stem, "end": segment.endUtc.timeIntervalSinceReferenceDate,
      "duration": segment.durationMs, "bytes": segment.bytes]
  }
  let after = stores.flatMap { $0.list().map(\.stem) }
  let restart = stores.flatMap { SegmentStore(folder: $0.folder).list().map(\.stem) }
  return ["name": c.name, "rows": rows, "cutoff": cutoff.timeIntervalSinceReferenceDate,
    "deleted": deleted, "tight": tight, "after": after, "restart": restart]
}

func elapsed(_ start: UInt64) -> Double {
  Double(DispatchTime.now().uptimeNanoseconds - start) / 1_000_000
}

let input = try Data(contentsOf: URL(fileURLWithPath: CommandLine.arguments[1]))
let fixtures = try JSONDecoder().decode([Fixture].self, from: input)
let output = try JSONSerialization.data(withJSONObject: fixtures.map(run), options: [.sortedKeys])
print(String(decoding: output, as: UTF8.self))
