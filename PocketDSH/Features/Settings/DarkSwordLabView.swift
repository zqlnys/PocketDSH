import SwiftUI
import WebKit

/// Serves one lab chain's files from the app bundle over a private URL scheme.
///
/// A custom scheme rather than a loopback HTTP server: no listening socket to manage, no App
/// Transport Security exception to add, and no port to collide with. The chain only fetches
/// relative URLs, and its `localHost` is `location.origin`, so it does not notice the scheme.
/// Used twice: "darksword" for the DarkSword bundle and "coruna" for the Coruna kit.
final class LabSchemeHandler: NSObject, WKURLSchemeHandler {
    let scheme: String
    private let root: URL

    init(root: URL, scheme: String) {
        self.root = root
        self.scheme = scheme
    }

    private func fileURL(for url: URL) -> URL? {
        // The worker builds URLs as host + "/" + "/sbx0_main_18.4.js", which yields a double
        // slash. A real HTTP server normalises that; this handler has to do it itself.
        var rel = url.path
        while rel.hasPrefix("/") { rel.removeFirst() }
        if rel.isEmpty { rel = "index.html" }
        // The handler is only reachable from inside this app, but path traversal is cheap to
        // refuse and keeps the mapping in one place.
        if rel.split(separator: "/").contains("..") { return nil }
        return root.appendingPathComponent(rel)
    }

    static func mimeType(for name: String) -> String {
        switch (name as NSString).pathExtension.lowercased() {
        case "html": return "text/html"
        case "js": return "text/javascript"
        case "json": return "application/json"
        case "dylib": return "application/octet-stream"
        case "bin": return "application/octet-stream"
        default: return "application/octet-stream"
        }
    }

    func webView(_ webView: WKWebView, start urlSchemeTask: WKURLSchemeTask) {
        guard let url = urlSchemeTask.request.url,
              let file = fileURL(for: url),
              let data = try? Data(contentsOf: file) else {
            urlSchemeTask.didFailWithError(NSError(domain: scheme, code: 404))
            return
        }
        let response = URLResponse(url: url,
                                   mimeType: Self.mimeType(for: file.lastPathComponent),
                                   expectedContentLength: data.count,
                                   textEncodingName: "utf-8")
        urlSchemeTask.didReceive(response)
        urlSchemeTask.didReceive(data)
        urlSchemeTask.didFinish()
    }

    func webView(_ webView: WKWebView, stop urlSchemeTask: WKURLSchemeTask) {}
}

/// The DarkSword lab screen. Lab only: loads the chain from the bundle into a WKWebView.
///
/// The js calls are the same files as `work/darksword-local` (probe build), so the page is
/// index.html -> frame.html -> rce_loader.js -> worker -> sbx0 -> sbx1 -> pe_main.js (probe).
/// Console output from the page is forwarded to the status strip at the bottom so a failed
/// stage says why without needing a console attached.
struct DarkSwordLabView: View {
    @Environment(\.dismiss) private var dismiss
    @State private var logLines: [String] = []
    @State private var reloadToken = 0

    private var folderPresent: Bool {
        Bundle.main.url(forResource: "darksword", withExtension: nil) != nil
    }

    var body: some View {
        NavigationStack {
            ZStack(alignment: .bottom) {
                if folderPresent {
                    LabWebView(scheme: "darksword", folder: "darksword",
                               entry: URL(string: "darksword://lab/index.html")!,
                               reloadToken: reloadToken) { line in
                        logLines.append(line)
                        if logLines.count > 200 { logLines.removeFirst(logLines.count - 200) }
                    }
                    .ignoresSafeArea(edges: .bottom)
                } else {
                    Text("darksword resources are not in this bundle")
                        .font(.caption.monospaced())
                        .foregroundStyle(PocketTheme.secondaryText)
                        .frame(maxWidth: .infinity, maxHeight: .infinity)
                }

                if !logLines.isEmpty {
                    ScrollView {
                        Text(logLines.suffix(6).joined(separator: "\n"))
                            .font(.system(.caption2, design: .monospaced))
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .textSelection(.enabled)
                    }
                    .frame(maxHeight: 110)
                    .padding(8)
                    .background(.black.opacity(0.75))
                    .foregroundStyle(.white)
                }
            }
            .navigationTitle("DarkSword Lab")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Close") { dismiss() }
                }
                ToolbarItem(placement: .primaryAction) {
                    Button("Reload") { reloadToken += 1 }
                }
            }
        }
    }
}

/// The Coruna lab screen: the iOS 13.0–17.2.1 chain (local-hostable Coruna kit).
///
/// Same shape as the DarkSword screen: WKWebView, a private scheme for the bundle folder,
/// console output forwarded to the strip. Entry is group.html, which picks Stage1/Stage2/Stage3
/// by the reported iOS version and then fetches payloads/ from the same scheme.
struct CorunaLabView: View {
    @Environment(\.dismiss) private var dismiss
    @State private var logLines: [String] = []
    @State private var reloadToken = 0

    private var folderPresent: Bool {
        Bundle.main.url(forResource: "coruna", withExtension: nil) != nil
    }

    var body: some View {
        NavigationStack {
            ZStack(alignment: .bottom) {
                if folderPresent {
                    LabWebView(scheme: "coruna", folder: "coruna",
                               entry: URL(string: "coruna://lab/group.html")!,
                               reloadToken: reloadToken) { line in
                        logLines.append(line)
                        if logLines.count > 200 { logLines.removeFirst(logLines.count - 200) }
                    }
                    .ignoresSafeArea(edges: .bottom)
                } else {
                    Text("coruna resources are not in this bundle")
                        .font(.caption.monospaced())
                        .foregroundStyle(PocketTheme.secondaryText)
                        .frame(maxWidth: .infinity, maxHeight: .infinity)
                }

                if !logLines.isEmpty {
                    ScrollView {
                        Text(logLines.suffix(6).joined(separator: "\n"))
                            .font(.system(.caption2, design: .monospaced))
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .textSelection(.enabled)
                    }
                    .frame(maxHeight: 110)
                    .padding(8)
                    .background(.black.opacity(0.75))
                    .foregroundStyle(.white)
                }
            }
            .navigationTitle("Coruna Lab")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Close") { dismiss() }
                }
                ToolbarItem(placement: .primaryAction) {
                    Button("Reload") { reloadToken += 1 }
                }
            }
        }
    }
}

private struct LabWebView: UIViewRepresentable {
    let scheme: String
    let folder: String
    let entry: URL
    let reloadToken: Int
    let onLog: (String) -> Void

    func makeCoordinator() -> Coordinator { Coordinator(onLog: onLog) }

    final class Coordinator: NSObject, WKScriptMessageHandler, WKNavigationDelegate {
        let onLog: (String) -> Void
        var lastToken = -1

        init(onLog: @escaping (String) -> Void) {
            self.onLog = onLog
        }

        func report(_ text: String) {
            DispatchQueue.main.async { self.onLog(text) }
        }

        func userContentController(_ controller: WKUserContentController,
                                   didReceive message: WKScriptMessage) {
            if let text = message.body as? String { report(text) }
        }

        func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
            report("loaded")
        }

        func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
            report("nav failed: \(error.localizedDescription)")
        }

        func webView(_ webView: WKWebView,
                     didFailProvisionalNavigation navigation: WKNavigation!,
                     withError error: Error) {
            report("provisional failed: \(error.localizedDescription)")
        }
    }

    func makeUIView(context: Context) -> WKWebView {
        let config = WKWebViewConfiguration()
        let controller = WKUserContentController()
        let hook = """
        (function () {
          function send(k, a) {
            try {
              window.webkit.messageHandlers.ds.postMessage(
                k + ': ' + Array.prototype.map.call(a, String).join(' '));
            } catch (e) {}
          }
          ['log', 'warn', 'error', 'info'].forEach(function (k) {
            var orig = console[k];
            console[k] = function () { send(k, arguments); orig.apply(console, arguments); };
          });
          window.addEventListener('error', function (e) { send('error', [e.message]); });
          window.addEventListener('unhandledrejection', function (e) {
            send('rejection', [String(e.reason)]);
          });
        })();
        """
        controller.addUserScript(WKUserScript(source: hook,
                                             injectionTime: .atDocumentStart,
                                             forMainFrameOnly: false))
        controller.add(context.coordinator, name: "ds")
        config.userContentController = controller

        if let root = Bundle.main.url(forResource: folder, withExtension: nil) {
            config.setURLSchemeHandler(LabSchemeHandler(root: root, scheme: scheme),
                                       forURLScheme: scheme)
        }

        let webView = WKWebView(frame: .zero, configuration: config)
        webView.navigationDelegate = context.coordinator
        return webView
    }

    func updateUIView(_ webView: WKWebView, context: Context) {
        guard context.coordinator.lastToken != reloadToken else { return }
        context.coordinator.lastToken = reloadToken
        webView.load(URLRequest(url: entry))
    }
}
