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
        browser.loadViewIfNeeded()
        browser.openFromOutside(url.absoluteString)
        return true
    }

    func applicationWillEnterForeground(_ app: UIApplication) { browser.connect() }

    func applicationDidEnterBackground(_ app: UIApplication) { browser.save() }
}

final class Browser: UIViewController, UITextFieldDelegate, WKNavigationDelegate, WKUIDelegate, WKURLSchemeHandler {
    static let home = "http://search.hi/"
    private let hi = Hi()
    private let conf = WKWebViewConfiguration()
    private(set) var tabs: [Tab] = []
    private(set) var current: Tab!
    var web: WKWebView! { current?.web }
    let history = Places(key: "history", limit: 2000)
    let bookmarks = Places(key: "bookmarks", limit: 2000)

    private let address = UITextField()
    private let progress = UIProgressView(progressViewStyle: .bar)
    private let page = UIView()
    private var bottom: UIStackView!
    private var reloadButton: UIButton!
    private var backButton: UIButton!
    private var forwardButton: UIButton!
    private var shareButton: UIButton!
    private var tabsButton: UIButton!
    private var proxy: ProxyConfiguration?
    private var tasks: [ObjectIdentifier: URLSessionTask] = [:]

    override func viewDidLoad() {
        super.viewDidLoad()
        view.backgroundColor = UIColor(red: 0.89, green: 0.92, blue: 0.93, alpha: 1)
        overrideUserInterfaceStyle = .light
        conf.setURLSchemeHandler(self, forURLScheme: "hi")

        address.borderStyle = .roundedRect
        address.placeholder = "Address or search"
        address.keyboardType = .webSearch
        address.returnKeyType = .go
        address.autocapitalizationType = .none
        address.autocorrectionType = .no
        address.clearButtonMode = .whileEditing
        address.delegate = self
        address.setContentHuggingPriority(.defaultLow, for: .horizontal)
        reloadButton = button("arrow.clockwise", "Reload") { [weak self] in
            guard let self, let t = self.current else { return }
            if t.web.isLoading { t.web.stopLoading() } else { self.reload(t) }
        }
        let top = UIStackView(arrangedSubviews: [address, reloadButton])
        top.spacing = 4
        top.isLayoutMarginsRelativeArrangement = true
        top.layoutMargins = UIEdgeInsets(top: 4, left: 8, bottom: 4, right: 4)

        backButton = button("chevron.left", "Back") { [weak self] in self?.web.goBack() }
        forwardButton = button("chevron.right", "Forward") { [weak self] in self?.web.goForward() }
        shareButton = button("square.and.arrow.up", "Share") { [weak self] in
            guard let self, let u = self.web.url else { return }
            self.share(self.hi.show(u), from: self.shareButton)
        }
        tabsButton = button("square.on.square", "Tabs") { [weak self] in self?.showTabs() }
        tabsButton.menu = UIMenu(children: [
            UIAction(title: "New Tab", image: UIImage(systemName: "plus.square.on.square")) { [weak self] _ in
                self?.newTab(Browser.home)
            },
            UIAction(title: "Close Tab", image: UIImage(systemName: "xmark"), attributes: .destructive) { [weak self] _ in
                if let t = self?.current { self?.close(t) }
            }])
        let menu = button("ellipsis.circle", "Menu") {}
        menu.showsMenuAsPrimaryAction = true
        menu.preferredMenuElementOrder = .fixed
        menu.menu = UIMenu(children: [UIDeferredMenuElement.uncached { [weak self] done in done(self?.menuItems() ?? []) }])
        for b in [backButton!, forwardButton!] { b.preferredMenuElementOrder = .fixed }
        bottom = UIStackView(arrangedSubviews: [backButton, forwardButton, shareButton, tabsButton, menu])
        bottom.distribution = .equalSpacing
        bottom.isLayoutMarginsRelativeArrangement = true
        bottom.layoutMargins = UIEdgeInsets(top: 2, left: 16, bottom: 2, right: 16)

        page.clipsToBounds = true
        let all = UIStackView(arrangedSubviews: [top, progress, page, bottom])
        all.axis = .vertical
        all.translatesAutoresizingMaskIntoConstraints = false
        view.addSubview(all)
        let g = view.safeAreaLayoutGuide
        NSLayoutConstraint.activate([
            all.topAnchor.constraint(equalTo: g.topAnchor), all.leadingAnchor.constraint(equalTo: g.leadingAnchor),
            all.trailingAnchor.constraint(equalTo: g.trailingAnchor),
            all.bottomAnchor.constraint(equalTo: view.keyboardLayoutGuide.topAnchor)])

        // The tabs of the last time, loaded as each is shown; an address the app was started with in a new one.
        let saved = UserDefaults.standard.stringArray(forKey: "tabs") ?? []
        for s in saved { addTab().pending = s }
        let opened = UserDefaults.standard.string(forKey: "open")
        if tabs.isEmpty || opened != nil { addTab().pending = opened ?? Browser.home }
        let i = opened != nil || saved.isEmpty ? tabs.count - 1 : UserDefaults.standard.integer(forKey: "tab")
        select(tabs[min(max(i, 0), tabs.count - 1)])
        connect()
    }

    private func button(_ image: String, _ label: String, _ act: @escaping () -> Void) -> UIButton {
        let b = UIButton(type: .system, primaryAction: UIAction(image: UIImage(systemName: image)) { _ in act() })
        b.accessibilityLabel = label
        b.widthAnchor.constraint(equalToConstant: 44).isActive = true
        b.heightAnchor.constraint(equalToConstant: 40).isActive = true
        return b
    }

    private func menuItems() -> [UIMenuElement] {
        guard let t = current else { return [] }
        let url = t.web.url.map(hi.show)
        let marked = url.map(bookmarks.contains) ?? false
        let none: UIMenuElement.Attributes = url == nil ? .disabled : []
        let places = [("Search", "search"), ("Forum", "forum"), ("Whois", "whois"), ("My Account", "accounts")]
        return [
            UIMenu(options: .displayInline, children: [
                UIAction(title: "New Tab", image: UIImage(systemName: "plus.square.on.square")) { [weak self] _ in
                    self?.newTab(Browser.home)
                },
                UIAction(title: "Bookmarks", image: UIImage(systemName: "book")) { [weak self] _ in self?.showBookmarks() },
                UIAction(title: "History", image: UIImage(systemName: "clock")) { [weak self] _ in self?.showHistory() }]),
            UIMenu(options: .displayInline, children: [
                UIAction(title: marked ? "Remove Bookmark" : "Add Bookmark", image: UIImage(systemName: marked ? "bookmark.slash" : "bookmark"),
                         attributes: none) { [weak self] _ in
                    guard let self, let url else { return }
                    if marked { self.bookmarks.remove(url) } else { self.bookmarks.add(url, t.web.title ?? "") }
                },
                UIAction(title: "Find on Page", image: UIImage(systemName: "doc.text.magnifyingglass"), attributes: none) { _ in
                    t.web.findInteraction?.presentFindNavigator(showingReplace: false)
                },
                UIAction(title: t.desktop ? "Request Mobile Website" : "Request Desktop Website",
                         image: UIImage(systemName: t.desktop ? "iphone" : "desktopcomputer"), attributes: none) { [weak self] _ in
                    t.desktop.toggle()
                    self?.reload(t)
                }]),
            UIMenu(options: .displayInline, children: places.map { name, host in
                UIAction(title: name) { [weak self] _ in self?.open("hi://\(host).hi/") }
            })]
    }

    // MARK: tabs

    @discardableResult
    private func addTab(_ c: WKWebViewConfiguration? = nil, after: Tab? = nil) -> Tab {
        let t = Tab(c ?? conf)
        let w = t.web
        w.navigationDelegate = self
        w.uiDelegate = self
        w.allowsBackForwardNavigationGestures = true
        w.isFindInteractionEnabled = true
        w.frame = page.bounds
        w.autoresizingMask = [.flexibleWidth, .flexibleHeight]
        let pull = UIRefreshControl()
        pull.addAction(UIAction { [weak self, weak t, weak pull] _ in
            if let t { self?.reload(t) }
            pull?.endRefreshing()
        }, for: .valueChanged)
        w.scrollView.refreshControl = pull
        let shown: (WKWebView) -> Void = { [weak self, weak t] _ in
            guard let self, let t, t === self.current else { return }
            self.showState()
        }
        t.watches = [
            w.observe(\.estimatedProgress) { w, _ in shown(w) },
            w.observe(\.isLoading) { w, _ in shown(w) },
            w.observe(\.canGoBack) { w, _ in shown(w) },
            w.observe(\.canGoForward) { w, _ in shown(w) },
            w.observe(\.url) { [weak self] w, _ in
                shown(w)
                self?.save()
            },
            w.observe(\.title) { [weak self] w, _ in
                guard let self, let u = w.url, let title = w.title, !title.isEmpty else { return }
                self.history.retitle(self.hi.show(u), title)
            }]
        if let after, let i = tabs.firstIndex(where: { $0 === after }) { tabs.insert(t, at: i + 1) } else { tabs.append(t) }
        return t
    }

    func select(_ t: Tab) {
        if current !== t {
            current?.web.removeFromSuperview()
            current = t
            t.web.frame = page.bounds
            page.addSubview(t.web)
        }
        if let p = t.pending {
            t.pending = nil
            open(p, in: t)
        }
        showState()
        save()
    }

    /// Opens an address in a new tab after the current one, shown at once or left in the background.
    func newTab(_ text: String, show: Bool = true) {
        let t = addTab(after: current)
        t.pending = text
        if show { select(t) } else { showState(); save() }
    }

    /// A hi:// link from another app: in a new tab, unless nothing has been opened yet.
    func openFromOutside(_ text: String) {
        if tabs.count == 1, let t = current, t.web.url == nil, !t.web.isLoading { open(text, in: t) } else { newTab(text) }
    }

    func close(_ t: Tab) {
        guard let i = tabs.firstIndex(where: { $0 === t }) else { return }
        tabs.remove(at: i)
        t.watches = []
        t.web.stopLoading()
        t.web.removeFromSuperview()
        if tabs.isEmpty {
            current = nil
            newTab(Browser.home)
        } else if t === current {
            current = nil
            select(tabs[min(i, tabs.count - 1)])
        } else {
            showState()
            save()
        }
    }

    func shownAddress(of t: Tab) -> String { t.web.url.map(hi.show) ?? t.pending ?? "" }

    func shownTitle(of t: Tab) -> String {
        if let s = t.web.title, !s.isEmpty { return s }
        let a = shownAddress(of: t)
        return a.isEmpty ? "New Tab" : a
    }

    private func tab(_ w: WKWebView) -> Tab? { tabs.first { $0.web === w } }

    /// Remembers the open tabs for the next launch.
    func save() {
        let d = UserDefaults.standard
        d.set(tabs.map { shownAddress(of: $0) }.map { $0.isEmpty ? Browser.home : $0 }, forKey: "tabs")
        d.set(tabs.firstIndex { $0 === current } ?? 0, forKey: "tab")
    }

    private func showState() {
        guard let t = current else { return }
        let w = t.web
        backButton.isEnabled = w.canGoBack
        forwardButton.isEnabled = w.canGoForward
        backButton.menu = steps(w.backForwardList.backList.reversed(), w)
        forwardButton.menu = steps(w.backForwardList.forwardList, w)
        shareButton.isEnabled = w.url != nil
        progress.progress = Float(w.estimatedProgress)
        progress.alpha = w.isLoading ? 1 : 0
        reloadButton.setImage(UIImage(systemName: w.isLoading ? "xmark" : "arrow.clockwise"), for: .normal)
        reloadButton.accessibilityLabel = w.isLoading ? "Stop" : "Reload"
        let n = tabs.count
        tabsButton.setImage(UIImage(systemName: n <= 50 ? "\(n).square" : "square.on.square"), for: .normal)
        tabsButton.accessibilityValue = "\(n)"
        if !address.isEditing { address.text = shownAddress(of: t) }
    }

    /// The pages a long press on back or forward offers.
    private func steps(_ items: [WKBackForwardListItem], _ w: WKWebView) -> UIMenu? {
        if items.isEmpty { return nil }
        return UIMenu(children: items.prefix(20).map { item in
            UIAction(title: item.title?.isEmpty == false ? item.title! : hi.show(item.url)) { [weak w] _ in _ = w?.go(to: item) }
        })
    }

    private func showTabs() {
        present(UINavigationController(rootViewController: TabsList(self)), animated: true)
    }

    private func showHistory() {
        present(UINavigationController(rootViewController: PlacesList("History", history, byDay: true) { [weak self] url, new in
            if new { self?.newTab(url) } else { self?.open(url) }
        }), animated: true)
    }

    private func showBookmarks() {
        present(UINavigationController(rootViewController: PlacesList("Bookmarks", bookmarks, byDay: false) { [weak self] url, new in
            if new { self?.newTab(url) } else { self?.open(url) }
        }), animated: true)
    }

    // MARK: the relay

    /// Starts the relay and points the web views at it, then looks for new endings.
    func connect() {
        guard current != nil else { return }
        hi.startRelay { [weak self] p in
            guard let self else { return }
            self.use(p)
            if let t = self.current, let w = t.pending { t.pending = nil; self.open(w, in: t) }
            self.hi.refresh { if $0, let p = self.proxy { self.use(self.hi.matching(p)) } }
        }
    }

    /// Every tab shares the one website data store, and so the proxy.
    private func use(_ p: ProxyConfiguration) {
        proxy = p
        conf.websiteDataStore.proxyConfigurations = [p]
    }

    private func load(_ s: String, in t: Tab) {
        guard let u = URL(string: s) else { return say("That address is not valid.") }
        t.web.load(URLRequest(url: u))
    }

    private func reload(_ t: Tab) {
        // After a failed first load there is nothing to reload.
        if t.web.url == nil { open(t === current ? address.text ?? Browser.home : Browser.home, in: t) } else { t.web.reload() }
    }

    /// Opens what was typed, or an address from a link, in the current tab.
    func open(_ typed: String) {
        guard let t = current else { return }
        open(typed, in: t)
    }

    private func open(_ typed: String, in t: Tab) {
        let text = typed.trimmingCharacters(in: .whitespacesAndNewlines)
        if text.isEmpty { return }
        if proxy == nil { t.pending = text; return }
        func has(_ re: String) -> Bool { text.range(of: re, options: [.regularExpression, .caseInsensitive]) != nil }
        let scheme = has("^(hi|https?)://")
        if !scheme && (text.contains(" ") || !has("^[^/]+\\.[a-z][^./]*(/.*)?$")) {
            var c = URLComponents(string: Browser.home + "search")!
            c.queryItems = [URLQueryItem(name: "q", value: text)]
            c.percentEncodedQuery = c.percentEncodedQuery?.replacingOccurrences(of: "+", with: "%2B")
            return load(c.string!, in: t)
        }
        let rest = scheme ? String(text[text.range(of: "://")!.upperBound...]) : text
        let host = URL(string: "http://" + rest)?.host
        let ordinary = scheme && !has("^hi:")
        if ordinary && !(has("^http:") && hi.mayBeHiHost(host)) { return load(hi.isHiHost(host) ? "http://" + rest : text, in: t) }
        if hi.isHiHost(host) { return load("http://" + rest, in: t) }
        // Perhaps an ending that was added since the list was fetched.
        hi.refresh { changed in
            if changed, let p = self.proxy { self.use(self.hi.matching(p)) }
            if self.hi.isHiHost(host) { self.load("http://" + rest, in: t) }
            else if ordinary { self.load(text, in: t) }
            else if !scheme { self.load("https://" + rest, in: t) }
            else { self.say("\(host ?? rest) is not a hi address.") }
        }
    }

    private func share(_ text: String, from source: UIView) {
        let s = UIActivityViewController(activityItems: [text], applicationActivities: nil)
        s.popoverPresentationController?.sourceView = source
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

    func textFieldDidBeginEditing(_ f: UITextField) {
        bottom.isHidden = true
        DispatchQueue.main.async { f.selectAll(nil) }
    }

    func textFieldDidEndEditing(_ f: UITextField) {
        bottom.isHidden = false
        showState()
    }

    // MARK: navigation

    func webView(_ w: WKWebView, decidePolicyFor a: WKNavigationAction, preferences: WKWebpagePreferences,
                 decisionHandler: @escaping (WKNavigationActionPolicy, WKWebpagePreferences) -> Void) {
        guard let url = a.request.url else { return decisionHandler(.cancel, preferences) }
        switch url.scheme?.lowercased() {
        case "hi":
            if a.targetFrame == nil { newTab(url.absoluteString) }
            else if a.targetFrame!.isMainFrame, let t = tab(w) { open(url.absoluteString, in: t) }
            decisionHandler(.cancel, preferences)
        case "mailto", "tel":
            if a.navigationType == .linkActivated { UIApplication.shared.open(url) }
            decisionHandler(.cancel, preferences)
        default:
            preferences.preferredContentMode = tab(w)?.desktop == true ? .desktop : .mobile
            decisionHandler(.allow, preferences)
        }
    }

    func webView(_ w: WKWebView, createWebViewWith c: WKWebViewConfiguration, for a: WKNavigationAction, windowFeatures: WKWindowFeatures) -> WKWebView? {
        // decidePolicyFor has already opened hi links in a new tab.
        if a.request.url?.scheme?.lowercased() == "hi" { return nil }
        let t = addTab(c, after: tab(w))
        select(t)
        return t.web
    }

    func webViewDidClose(_ w: WKWebView) {
        if let t = tab(w) { close(t) }
    }

    func webView(_ w: WKWebView, contextMenuConfigurationForElement e: WKContextMenuElementInfo,
                 completionHandler: @escaping (UIContextMenuConfiguration?) -> Void) {
        guard let u = e.linkURL, ["hi", "http", "https"].contains(u.scheme?.lowercased() ?? "") else { return completionHandler(nil) }
        let link = hi.show(u)
        completionHandler(UIContextMenuConfiguration(identifier: nil, previewProvider: nil) { [weak self] _ in
            UIMenu(title: link, children: [
                UIAction(title: "Open in New Tab", image: UIImage(systemName: "plus.square.on.square")) { _ in self?.newTab(link) },
                UIAction(title: "Open in Background", image: UIImage(systemName: "square.on.square")) { _ in
                    self?.newTab(link, show: false)
                },
                UIAction(title: "Copy Link", image: UIImage(systemName: "doc.on.doc")) { _ in UIPasteboard.general.string = link },
                UIAction(title: "Share Link", image: UIImage(systemName: "square.and.arrow.up")) { _ in
                    if let self { self.share(link, from: self.address) }
                }])
        })
    }

    func webView(_ w: WKWebView, didFinish n: WKNavigation!) {
        guard let t = tab(w), let u = w.url, ["http", "https"].contains(u.scheme ?? "") else { return }
        if let e = t.errorPage, e === n { return }
        history.add(hi.show(u), w.title ?? "")
    }

    func webView(_ w: WKWebView, didFailProvisionalNavigation n: WKNavigation!, withError err: Error) {
        let e = err as NSError
        if e.code == NSURLErrorCancelled || e.domain == "WebKitErrorDomain" { return }
        let text = e.localizedDescription.replacingOccurrences(of: "&", with: "&amp;").replacingOccurrences(of: "<", with: "&lt;")
        let url = e.userInfo[NSURLErrorFailingURLErrorKey] as? URL ?? URL(string: Browser.home)!
        tab(w)?.errorPage = w.loadSimulatedRequest(URLRequest(url: url), responseHTML:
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
