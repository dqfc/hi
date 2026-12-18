import UIKit
import WebKit

/// One page with its own back and forward list.
final class Tab {
    let web: WKWebView
    /// The address to open once the tab is shown and the relay is ready.
    var pending: String?
    var desktop = false
    /// The page that says a page could not be opened, which is kept out of history.
    var errorPage: WKNavigation?
    var watches: [NSKeyValueObservation] = []

    init(_ conf: WKWebViewConfiguration) { web = WKWebView(frame: .zero, configuration: conf) }
}

/// The open tabs: tap to switch, swipe to close.
final class TabsList: UITableViewController {
    private unowned let browser: Browser

    init(_ browser: Browser) {
        self.browser = browser
        super.init(style: .insetGrouped)
    }

    required init?(coder: NSCoder) { fatalError() }

    override func viewDidLoad() {
        super.viewDidLoad()
        navigationItem.rightBarButtonItems = [
            UIBarButtonItem(systemItem: .done, primaryAction: UIAction { [weak self] _ in self?.dismiss(animated: true) }),
            UIBarButtonItem(systemItem: .add, primaryAction: UIAction { [weak self] _ in
                self?.dismiss(animated: true)
                self?.browser.newTab(Browser.home)
            })]
        navigationItem.leftBarButtonItem = UIBarButtonItem(title: "Close All", primaryAction: UIAction { [weak self] _ in
            self?.confirmCloseAll()
        })
        update()
    }

    private func update() {
        title = browser.tabs.count == 1 ? "1 Tab" : "\(browser.tabs.count) Tabs"
        tableView.reloadData()
    }

    private func confirmCloseAll() {
        let a = UIAlertController(title: nil, message: nil, preferredStyle: .actionSheet)
        a.addAction(UIAlertAction(title: "Close All \(browser.tabs.count) Tabs", style: .destructive) { [weak self] _ in
            guard let self else { return }
            for t in self.browser.tabs { self.browser.close(t) }
            self.dismiss(animated: true)
        })
        a.addAction(UIAlertAction(title: "Cancel", style: .cancel))
        a.popoverPresentationController?.barButtonItem = navigationItem.leftBarButtonItem
        present(a, animated: true)
    }

    override func tableView(_ t: UITableView, numberOfRowsInSection s: Int) -> Int { browser.tabs.count }

    override func tableView(_ t: UITableView, cellForRowAt i: IndexPath) -> UITableViewCell {
        let c = t.dequeueReusableCell(withIdentifier: "tab") ?? UITableViewCell(style: .default, reuseIdentifier: "tab")
        let tab = browser.tabs[i.row]
        var content = UIListContentConfiguration.subtitleCell()
        content.text = browser.shownTitle(of: tab)
        content.secondaryText = browser.shownAddress(of: tab)
        content.secondaryTextProperties.color = .secondaryLabel
        content.textProperties.numberOfLines = 1
        content.secondaryTextProperties.numberOfLines = 1
        c.contentConfiguration = content
        c.accessoryType = tab === browser.current ? .checkmark : .none
        return c
    }

    override func tableView(_ t: UITableView, didSelectRowAt i: IndexPath) {
        browser.select(browser.tabs[i.row])
        dismiss(animated: true)
    }

    override func tableView(_ t: UITableView, trailingSwipeActionsConfigurationForRowAt i: IndexPath) -> UISwipeActionsConfiguration? {
        let tab = browser.tabs[i.row]
        return UISwipeActionsConfiguration(actions: [UIContextualAction(style: .destructive, title: "Close") { [weak self] _, _, done in
            guard let self else { return done(false) }
            let last = self.browser.tabs.count == 1
            self.browser.close(tab)
            done(true)
            if last { self.dismiss(animated: true) } else { self.update() }
        }])
    }
}
