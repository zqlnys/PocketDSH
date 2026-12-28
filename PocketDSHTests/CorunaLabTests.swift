import XCTest
@testable import PocketDSH

/// The Coruna lab loads its kit from `Resources/coruna` (folder reference in project.yml).
/// These check the bundle the app actually ships, not the source tree.
final class CorunaLabTests: XCTestCase {
    private func bundleRoot() -> URL? {
        for candidate in [Bundle(for: type(of: self)), Bundle.main] {
            if let url = candidate.url(forResource: "coruna", withExtension: nil) {
                return url
            }
        }
        return nil
    }

    func testCorunaStagesAreInTheBundle() throws {
        let root = try XCTUnwrap(bundleRoot(), "coruna is not in the bundle")
        let required = [
            "group.html", "platform_module.js", "utility_module.js",
            "Stage1_13.0_15.1.1_buffout.js", "Stage1_15.2_15.5_jacurutu.js",
            "Stage1_15.6_16.1.2_bluebird.js", "Stage1_16.2_16.5.1_terrorbird.js",
            "Stage1_16.6_17.2.1_cassowary.js",
            "Stage2_13.0_14.x_breezy.js", "Stage2_15.0_16.2_breezy15.js",
            "Stage2_16.3_16.5.1_seedbell.js", "Stage2_16.6_16.7.12_seedbell.js",
            "Stage2_16.6_17.2.1_seedbell_pre.js", "Stage2_17.0_17.2.1_seedbell.js",
            "Stage3_VariantA.js", "Stage3_VariantB.js"
        ]
        let fm = FileManager.default
        for name in required {
            XCTAssertTrue(fm.fileExists(atPath: root.appendingPathComponent(name).path),
                          "missing from bundle: \(name)")
        }
    }

    func testCorunaPayloadsAreInTheBundle() throws {
        let root = try XCTUnwrap(bundleRoot())
        let manifest = root.appendingPathComponent("payloads/manifest.json")
        XCTAssertTrue(FileManager.default.fileExists(atPath: manifest.path), "payloads manifest missing")
        let data = try Data(contentsOf: manifest)
        let json = try XCTUnwrap(JSONSerialization.jsonObject(with: data) as? [String: Any])
        XCTAssertGreaterThan(json.count, 5, "payload manifest is empty")
        // one known entry from the kit must have its dylib files on disk
        let hash = try XCTUnwrap(json.keys.first)
        let entries = try XCTUnwrap(json[hash] as? [[String: Any]])
        for e in entries {
            let file = try XCTUnwrap(e["file"] as? String)
            let path = root.appendingPathComponent("payloads/\(hash)/\(file)").path
            XCTAssertTrue(FileManager.default.fileExists(atPath: path),
                          "missing payload file: \(hash)/\(file)")
        }
    }
}
