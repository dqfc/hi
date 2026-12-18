import XCTest
@testable import HiBrowser

/// Opens the real hi network.
@MainActor
final class LiveTests: XCTestCase {
    private var browser: Browser { (UIApplication.shared.delegate as! AppDelegate).browser }

    private func js(_ s: String) async -> String? {
        await withCheckedContinuation { c in
            browser.web.evaluateJavaScript("String(\(s))") { v, _ in c.resume(returning: v as? String) }
        }
    }

    private func expect(_ s: String, _ want: String) async throws {
        var got = ""
        for _ in 0..<60 {
            got = await js(s) ?? "no answer"
            if got.contains(want) { return }
            try await Task.sleep(nanoseconds: 500_000_000)
        }
        let page = await js("location.href + ' ' + document.body.innerText")
        XCTFail("\(s) is \(got), not \(want). Page: \(page ?? "none")")
    }

    func testOpensHiSites() async throws {
        continueAfterFailure = false
        try await expect("document.title", "search.hi")
        _ = await js("[...document.links].find(l => l.href.startsWith('hi://whois.hi')).click()")
        try await expect("document.title", "whois.hi")
        browser.open("hi://accounts.hi/login")
        try await expect("location.href", "http://accounts.hi/login")
        try await expect("document.forms.length > 0", "true")
        browser.open("forum search words")
        try await expect("location.pathname", "/search")
        // An ordinary site does not go through the relay, which would refuse it.
        browser.open("example.com")
        try await expect("document.title", "Example Domain")
        // The relay is restarted whenever the app comes back.
        browser.connect()
        try await Task.sleep(nanoseconds: 2_000_000_000)
        browser.open("hi://search.hi/")
        try await expect("document.title", "search.hi")
    }

    func testTabsHistoryAndForward() async throws {
        continueAfterFailure = false
        let n = browser.tabs.count
        browser.newTab("hi://whois.hi/")
        XCTAssertEqual(browser.tabs.count, n + 1)
        try await expect("location.host", "whois.hi")
        browser.open("hi://forum.hi/")
        try await expect("location.host", "forum.hi")
        browser.web.goBack()
        try await expect("location.host", "whois.hi")
        XCTAssertTrue(browser.web.canGoForward)
        browser.web.goForward()
        try await expect("location.host", "forum.hi")
        XCTAssertTrue(browser.history.contains("hi://whois.hi/"))
        XCTAssertTrue(browser.history.contains("hi://forum.hi/"))
        browser.close(browser.current)
        XCTAssertEqual(browser.tabs.count, n)
    }
}
