import Network
import UIKit
import WebKit

@main
final class AppDelegate: UIResponder, UIApplicationDelegate {
    var window: UIWindow?
    let browser = Browser()

    func application(_ app: UIApplication, didFinishLaunchingWithOptions o: [UIApplication.LaunchOptionsKey: Any]?) -> Bool {
        window = UIWindow(frame: UIScreen.main.bounds)
        window?.rootViewController = browser
        window?.makeKeyAndVisible()
        return true
    }

    func application(_ app: UIApplication, open url: URL, options: [UIApplication.OpenURLOptionsKey: Any]) -> Bool {
        browser.open(url.absoluteString)
        return true
    }

    func applicationWillEnterForeground(_ app: UIApplication) { browser.connect() }
}

final class Browser: UIViewController, UITextFieldDelegate, WKNavigationDelegate, WKUIDelegate, WKURLSchemeHandler {
    static let home = "http://search.hi/"
    private let hi = Hi()
    private(set) var web: WKWebView!
    private let address = UITextField()
    private let progress = UIProgressView(progressViewStyle: .bar)
    private var watches: [NSKeyValueObservation] = []
    private var proxy: ProxyConfiguration?
    private var waiting: String? = UserDefaults.standard.string(forKey: "open") ?? Browser.home
    private var tasks: [ObjectIdentifier: URLSessionTask] = [:]

    override func viewDidLoad() {
        super.viewDidLoad()
        view.backgroundColor = UIColor(red: 0.89, green: 0.92, blue: 0.93, alpha: 1)
        overrideUserInterfaceStyle = .light
        let conf = WKWebViewConfiguration()
        conf.setURLSchemeHandler(self, forURLScheme: "hi")
        web = WKWebView(frame: .zero, configuration: conf)
        web.navigationDelegate = self
        web.uiDelegate = self
        web.allowsBackForwardNavigationGestures = true

        address.borderStyle = .roundedRect
        address.placeholder = "Address or search"
        address.keyboardType = .webSearch
        address.returnKeyType = .go
        address.autocapitalizationType = .none
        address.autocorrectionType = .no
        address.clearButtonMode = .whileEditing
        address.delegate = self
        address.setContentHuggingPriority(.defaultLow, for: .horizontal)

        let menu = button("line.3.horizontal", "Menu") {}
        menu.showsMenuAsPrimaryAction = true
        let places = [("Search", "search"), ("Forum", "forum"), ("Whois", "whois"), ("My Account", "accounts")]
        var items: [UIMenuElement] = places.map { name, host in
            UIAction(title: name) { [weak self] _ in self?.open("hi://\(host).hi/") }
        }
        items.append(UIAction(title: "Forward") { [weak self] _ in self?.web.goForward() })
        items.append(UIAction(title: "Share address") { [weak self] _ in self?.share() })
        menu.menu = UIMenu(children: items)
        let bar = UIStackView(arrangedSubviews: [
            button("chevron.left", "Back") { [weak self] in self?.web.goBack() }, address,
            button("arrow.clockwise", "Reload") { [weak self] in self?.reload() }, menu])
        bar.spacing = 4
        bar.isLayoutMarginsRelativeArrangement = true
        bar.layoutMargins = UIEdgeInsets(top: 4, left: 4, bottom: 4, right: 4)
        let all = UIStackView(arrangedSubviews: [bar, progress, web])
        all.axis = .vertical
        all.translatesAutoresizingMaskIntoConstraints = false
        view.addSubview(all)
        let g = view.safeAreaLayoutGuide
        NSLayoutConstraint.activate([
            all.topAnchor.constraint(equalTo: g.topAnchor), all.leadingAnchor.constraint(equalTo: g.leadingAnchor),
            all.trailingAnchor.constraint(equalTo: g.trailingAnchor),
            all.bottomAnchor.constraint(equalTo: view.keyboardLayoutGuide.topAnchor)])
        watches = [
            web.observe(\.estimatedProgress) { [weak self] w, _ in
                self?.progress.progress = Float(w.estimatedProgress)
                self?.progress.alpha = w.estimatedProgress < 1 ? 1 : 0
            },
            web.observe(\.url) { [weak self] w, _ in
                guard let self, let u = w.url, !self.address.isEditing else { return }
                self.address.text = self.hi.show(u)
            }]
        connect()
    }

    private func button(_ image: String, _ label: String, _ act: @escaping () -> Void) -> UIButton {
        let b = UIButton(type: .system, primaryAction: UIAction(image: UIImage(systemName: image)) { _ in act() })
        b.accessibilityLabel = label
        b.widthAnchor.constraint(equalToConstant: 40).isActive = true
        b.heightAnchor.constraint(equalToConstant: 40).isActive = true
        return b
    }

    /// Starts the relay and points the web view at it, then looks for new endings.
    func connect() {
        guard web != nil else { return }
        hi.startRelay { [weak self] p in
            guard let self else { return }
            self.use(p)
            if let w = self.waiting { self.waiting = nil; self.open(w) }
            self.hi.refresh { if $0, let p = self.proxy { self.use(self.hi.matching(p)) } }
        }
    }

    private func use(_ p: ProxyConfiguration) {
        proxy = p
        web.configuration.websiteDataStore.proxyConfigurations = [p]
    }

    private func load(_ s: String) {
        guard let u = URL(string: s) else { return say("That address is not valid.") }
        web.load(URLRequest(url: u))
    }

    private func reload() {
        // After a failed first load there is nothing to reload.
        if web.url == nil { open(address.text ?? Browser.home) } else { web.reload() }
    }

    /// Opens what was typed, or an address from a link.
    func open(_ typed: String) {
        let text = typed.trimmingCharacters(in: .whitespacesAndNewlines)
        if text.isEmpty { return }
        if proxy == nil { waiting = text; return }
        func has(_ re: String) -> Bool { text.range(of: re, options: [.regularExpression, .caseInsensitive]) != nil }
        let scheme = has("^(hi|https?)://")
        if !scheme && (text.contains(" ") || !has("^[^/]+\\.[a-z][^./]*(/.*)?$")) {
            var c = URLComponents(string: Browser.home + "search")!
            c.queryItems = [URLQueryItem(name: "q", value: text)]
            c.percentEncodedQuery = c.percentEncodedQuery?.replacingOccurrences(of: "+", with: "%2B")
            return load(c.string!)
        }
        let rest = scheme ? String(text[text.range(of: "://")!.upperBound...]) : text
        let host = URL(string: "http://" + rest)?.host
        let ordinary = scheme && !has("^hi:")
        if ordinary && !(has("^http:") && hi.mayBeHiHost(host)) { return load(hi.isHiHost(host) ? "http://" + rest : text) }
        if hi.isHiHost(host) { return load("http://" + rest) }
        // Perhaps an ending that was added since the list was fetched.
        hi.refresh { changed in
            if changed, let p = self.proxy { self.use(self.hi.matching(p)) }
            if self.hi.isHiHost(host) { self.load("http://" + rest) }
            else if ordinary { self.load(text) }
            else if !scheme { self.load("https://" + rest) }
            else { self.say("\(host ?? rest) is not a hi address.") }
        }
    }

    private func share() {
        guard let u = web.url else { return }
        let s = UIActivityViewController(activityItems: [hi.show(u)], applicationActivities: nil)
        s.popoverPresentationController?.sourceView = address
        present(s, animated: true)
    }

    private func say(_ text: String, _ done: @escaping () -> Void = {}) {
        let a = UIAlertController(title: nil, message: text, preferredStyle: .alert)
        a.addAction(UIAlertAction(title: "OK", style: .default) { _ in done() })
        ask(a, done)
    }

    /// Presents an alert, or gives the default answer if one is already showing.
    private func ask(_ a: UIAlertController, _ otherwise: () -> Void) {
        if presentedViewController == nil { present(a, animated: true) } else { otherwise() }
    }

    func textFieldShouldReturn(_ f: UITextField) -> Bool {
        f.resignFirstResponder()
        open(f.text ?? "")
        return true
    }

    func textFieldDidBeginEditing(_ f: UITextField) { DispatchQueue.main.async { f.selectAll(nil) } }

    // MARK: navigation

    func webView(_ w: WKWebView, decidePolicyFor a: WKNavigationAction, decisionHandler: @escaping (WKNavigationActionPolicy) -> Void) {
        guard let url = a.request.url else { return decisionHandler(.cancel) }
        switch url.scheme?.lowercased() {
        case "hi":
            if a.targetFrame?.isMainFrame != false { open(url.absoluteString) }
            decisionHandler(.cancel)
        case "mailto", "tel":
            if a.navigationType == .linkActivated { UIApplication.shared.open(url) }
            decisionHandler(.cancel)
        default: decisionHandler(.allow)
        }
    }

    func webView(_ w: WKWebView, createWebViewWith c: WKWebViewConfiguration, for a: WKNavigationAction, windowFeatures: WKWindowFeatures) -> WKWebView? {
        // There are no tabs: new windows open in place. decidePolicyFor has already dealt with hi links.
        if a.request.url?.scheme != "hi" { w.load(a.request) }
        return nil
    }

    func webView(_ w: WKWebView, didFailProvisionalNavigation n: WKNavigation!, withError err: Error) {
        let e = err as NSError
        if e.code == NSURLErrorCancelled || e.domain == "WebKitErrorDomain" { return }
        let text = e.localizedDescription.replacingOccurrences(of: "&", with: "&amp;").replacingOccurrences(of: "<", with: "&lt;")
        let url = e.userInfo[NSURLErrorFailingURLErrorKey] as? URL ?? URL(string: Browser.home)!
        w.loadSimulatedRequest(URLRequest(url: url), responseHTML:
            "<meta name=viewport content='width=device-width'><title>Not connected</title><body style='font-family:sans-serif;margin:24px'><h3>The page could not be opened</h3><p>\(text)</p>")
    }

    func webView(_ w: WKWebView, runJavaScriptAlertPanelWithMessage m: String, initiatedByFrame f: WKFrameInfo, completionHandler: @escaping () -> Void) {
        say(m, completionHandler)
    }

    func webView(_ w: WKWebView, runJavaScriptConfirmPanelWithMessage m: String, initiatedByFrame f: WKFrameInfo, completionHandler: @escaping (Bool) -> Void) {
        let a = UIAlertController(title: nil, message: m, preferredStyle: .alert)
        a.addAction(UIAlertAction(title: "Cancel", style: .cancel) { _ in completionHandler(false) })
        a.addAction(UIAlertAction(title: "OK", style: .default) { _ in completionHandler(true) })
        ask(a) { completionHandler(false) }
    }

    func webView(_ w: WKWebView, runJavaScriptTextInputPanelWithPrompt m: String, defaultText: String?, initiatedByFrame f: WKFrameInfo, completionHandler: @escaping (String?) -> Void) {
        let a = UIAlertController(title: nil, message: m, preferredStyle: .alert)
        a.addTextField { $0.text = defaultText }
        a.addAction(UIAlertAction(title: "Cancel", style: .cancel) { _ in completionHandler(nil) })
        a.addAction(UIAlertAction(title: "OK", style: .default) { [weak a] _ in completionHandler(a?.textFields?.first?.text) })
        ask(a) { completionHandler(nil) }
    }

    // MARK: pictures, styles and scripts that a page names by hi:// address

    func webView(_ w: WKWebView, start t: WKURLSchemeTask) {
        guard let u = t.request.url, hi.isHiHost(u.host), let p = proxy,
              let http = URL(string: "http" + u.absoluteString.dropFirst(2)) else {
            return t.didFailWithError(URLError(.unsupportedURL))
        }
        let conf = URLSessionConfiguration.ephemeral
        conf.proxyConfigurations = [p]
        let session = URLSession(configuration: conf)
        let id = ObjectIdentifier(t)
        let task = session.dataTask(with: http) { data, res, err in
            DispatchQueue.main.async {
                guard self.tasks.removeValue(forKey: id) != nil else { return } // stopped
                guard let data, let r = res as? HTTPURLResponse else { return t.didFailWithError(err ?? URLError(.unknown)) }
                var head: [String: String] = [:]
                for k in ["Content-Type", "Access-Control-Allow-Origin"] { head[k] = r.value(forHTTPHeaderField: k) }
                t.didReceive(HTTPURLResponse(url: u, statusCode: r.statusCode, httpVersion: "HTTP/1.1", headerFields: head)!)
                t.didReceive(data)
                t.didFinish()
            }
        }
        tasks[id] = task
        task.resume()
        session.finishTasksAndInvalidate()
    }

    func webView(_ w: WKWebView, stop t: WKURLSchemeTask) {
        tasks.removeValue(forKey: ObjectIdentifier(t))?.cancel()
    }
}
