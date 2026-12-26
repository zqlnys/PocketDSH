import XCTest
@testable import PocketDSH

/// The DarkSword lab loads its scripts from `Resources/darksword`, which project.yml adds as a
/// folder reference. If that declaration ever drops out the app still compiles and the screen
/// simply stays empty; this checks the bundle the app actually ships.
final class DarkSwordLabTests: XCTestCase {
    private func bundleRoot() -> URL? {
        for candidate in [Bundle(for: type(of: self)), Bundle.main] {
            if let url = candidate.url(forResource: "darksword", withExtension: nil) {
                return url
            }
        }
        return nil
    }

    func testDarkswordChainFilesAreInTheBundle() throws {
        let root = try XCTUnwrap(bundleRoot(), "darksword is not in the bundle")
        let required = [
            "index.html", "frame.html", "rce_loader.js",
            "rce_worker_18.6.js", "rce_worker_18.4.js",
            "rce_module.js", "rce_module_18.6.js",
            "sbx0_main_18.4.js", "sbx1_main.js", "pe_stage_1.js", "pe_main.js"
        ]
        let fm = FileManager.default
        for name in required {
            XCTAssertTrue(fm.fileExists(atPath: root.appendingPathComponent(name).path),
                          "missing from bundle: \(name)")
        }
    }

    func testDarkswordRunsTheProbeBuild() throws {
        let root = try XCTUnwrap(bundleRoot())
        let pe = try String(contentsOf: root.appendingPathComponent("pe_main.js"), encoding: .utf8)
        XCTAssertTrue(pe.contains("darksword-probe"), "pe_main.js is not the probe build")
        // The original data-stealing modules must not be in this bundle.
        XCTAssertFalse(pe.contains("keychain_copier"), "bundle carries the data-stealing build")
    }
}
