import UIKit

/// A visited or bookmarked page, by the address shown to the user (hi://… for hi sites).
struct Place: Codable {
    var url: String
    var title: String
    var time: Date
}

/// A list of pages kept between launches, newest first, each address once.
final class Places {
    private let key: String
    private let limit: Int
    private(set) var all: [Place]

    init(key: String, limit: Int) {
        self.key = key
        self.limit = limit
        all = UserDefaults.standard.data(forKey: key).flatMap { try? JSONDecoder().decode([Place].self, from: $0) } ?? []
    }

    func contains(_ url: String) -> Bool { all.contains { $0.url == url } }

    func add(_ url: String, _ title: String) {
        all.removeAll { $0.url == url }
        all.insert(Place(url: url, title: title, time: Date()), at: 0)
        if all.count > limit { all.removeLast(all.count - limit) }
        save()
    }

    /// Pages often set their title after they have loaded.
    func retitle(_ url: String, _ title: String) {
        guard let i = all.firstIndex(where: { $0.url == url }), all[i].title != title else { return }
        all[i].title = title
        save()
    }

    func remove(_ url: String) {
        all.removeAll { $0.url == url }
        save()
    }

    func clear() {
        all = []
        save()
    }

    private func save() { UserDefaults.standard.set(try? JSONEncoder().encode(all), forKey: key) }
}

/// Bookmarks or history, with search; a page is opened by `pick(address, inNewTab)`.
final class PlacesList: UITableViewController, UISearchResultsUpdating {
    private let places: Places
    private let byDay: Bool
    private let pick: (String, Bool) -> Void
    private var sections: [(String, [Place])] = []
    private var filter = ""

    init(_ title: String, _ places: Places, byDay: Bool, pick: @escaping (String, Bool) -> Void) {
        self.places = places
        self.byDay = byDay
        self.pick = pick
        super.init(style: .insetGrouped)
        self.title = title
    }

    required init?(coder: NSCoder) { fatalError() }

    override func viewDidLoad() {
        super.viewDidLoad()
        navigationItem.rightBarButtonItem = UIBarButtonItem(systemItem: .done, primaryAction: UIAction { [weak self] _ in
            self?.dismiss(animated: true)
        })
        if byDay {
            navigationItem.leftBarButtonItem = UIBarButtonItem(title: "Clear", primaryAction: UIAction { [weak self] _ in
                self?.confirmClear()
            })
        }
        let s = UISearchController(searchResultsController: nil)
        s.searchResultsUpdater = self
        s.obscuresBackgroundDuringPresentation = false
        navigationItem.searchController = s
        navigationItem.hidesSearchBarWhenScrolling = false
        reload()
    }

    private func confirmClear() {
        let a = UIAlertController(title: "Clear all history?", message: nil, preferredStyle: .actionSheet)
        a.addAction(UIAlertAction(title: "Clear History", style: .destructive) { [weak self] _ in
            self?.places.clear()
            self?.reload()
        })
        a.addAction(UIAlertAction(title: "Cancel", style: .cancel))
        a.popoverPresentationController?.barButtonItem = navigationItem.leftBarButtonItem
        present(a, animated: true)
    }

    func updateSearchResults(for s: UISearchController) {
        filter = s.searchBar.text?.trimmingCharacters(in: .whitespaces) ?? ""
        reload()
    }

    private func reload() {
        let list = places.all.filter {
            filter.isEmpty || $0.title.localizedCaseInsensitiveContains(filter) || $0.url.localizedCaseInsensitiveContains(filter)
        }
        sections = []
        if byDay {
            let day = DateFormatter()
            day.dateStyle = .full
            day.timeStyle = .none
            day.doesRelativeDateFormatting = true
            for p in list {
                let d = day.string(from: p.time)
                if sections.last?.0 == d { sections[sections.count - 1].1.append(p) } else { sections.append((d, [p])) }
            }
        } else if !list.isEmpty {
            sections = [("", list)]
        }
        let empty = UILabel()
        empty.text = filter.isEmpty ? (byDay ? "No history" : "No bookmarks") : "No results"
        empty.textAlignment = .center
        empty.textColor = .secondaryLabel
        tableView.backgroundView = sections.isEmpty ? empty : nil
        tableView.reloadData()
    }

    private func place(_ i: IndexPath) -> Place { sections[i.section].1[i.row] }

    override func numberOfSections(in t: UITableView) -> Int { sections.count }

    override func tableView(_ t: UITableView, numberOfRowsInSection s: Int) -> Int { sections[s].1.count }

    override func tableView(_ t: UITableView, titleForHeaderInSection s: Int) -> String? {
        sections[s].0.isEmpty ? nil : sections[s].0
    }

    override func tableView(_ t: UITableView, cellForRowAt i: IndexPath) -> UITableViewCell {
        let c = t.dequeueReusableCell(withIdentifier: "place") ?? UITableViewCell(style: .default, reuseIdentifier: "place")
        let p = place(i)
        var content = UIListContentConfiguration.subtitleCell()
        content.text = p.title.isEmpty ? p.url : p.title
        content.secondaryText = p.url
        content.secondaryTextProperties.color = .secondaryLabel
        content.textProperties.numberOfLines = 1
        content.secondaryTextProperties.numberOfLines = 1
        c.contentConfiguration = content
        return c
    }

    override func tableView(_ t: UITableView, didSelectRowAt i: IndexPath) {
        let url = place(i).url
        dismiss(animated: true)
        pick(url, false)
    }

    override func tableView(_ t: UITableView, trailingSwipeActionsConfigurationForRowAt i: IndexPath) -> UISwipeActionsConfiguration? {
        let url = place(i).url
        return UISwipeActionsConfiguration(actions: [UIContextualAction(style: .destructive, title: "Delete") { [weak self] _, _, done in
            self?.places.remove(url)
            self?.reload()
            done(true)
        }])
    }

    override func tableView(_ t: UITableView, contextMenuConfigurationForRowAt i: IndexPath, point: CGPoint) -> UIContextMenuConfiguration? {
        let url = place(i).url
        return UIContextMenuConfiguration(identifier: nil, previewProvider: nil) { [weak self] _ in
            UIMenu(children: [
                UIAction(title: "Open in New Tab", image: UIImage(systemName: "plus.square.on.square")) { _ in
                    self?.dismiss(animated: true)
                    self?.pick(url, true)
                },
                UIAction(title: "Copy Link", image: UIImage(systemName: "doc.on.doc")) { _ in UIPasteboard.general.string = url },
                UIAction(title: "Delete", image: UIImage(systemName: "trash"), attributes: .destructive) { _ in
                    self?.places.remove(url)
                    self?.reload()
                }])
        }
    }
}
