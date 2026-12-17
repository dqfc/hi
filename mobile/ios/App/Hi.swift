import Foundation
import Network
import Security

/// The hi network: which names belong to it, and a relay on this device through
/// which the web view reaches the central server over TLS.
final class Hi {
    static let host = "64.181.238.236"
    static let port: UInt16 = 8477

    private(set) var tlds: [String] = ["hi"]
    private var real: Set<String> = ["local", "localhost", "onion", "internal", "test", "invalid", "example",
                                     "home", "corp", "lan", "mail", "arpa", "alt"]
    private let authority: SecCertificate
    private let queue = DispatchQueue(label: "hi.relay")
    private var listener: NWListener?

    init() {
        func resource(_ name: String, _ ext: String) -> String {
            try! String(contentsOf: Bundle.main.url(forResource: name, withExtension: ext)!, encoding: .utf8)
        }
        let pem = resource("ca", "pem").split(whereSeparator: \.isNewline).filter { !$0.hasPrefix("-") }.joined()
        authority = SecCertificateCreateWithData(nil, Data(base64Encoded: pem)! as CFData)!
        real.formUnion(resource("iana-tlds", "txt").split(whereSeparator: \.isNewline).filter { !$0.hasPrefix("#") }.map(String.init))
        tlds = clean(UserDefaults.standard.stringArray(forKey: "tlds") ?? ["hi", "wd", "qqq"])
    }

    /// Keeps the well-formed endings that are not endings of the public internet.
    private func clean(_ list: [String]) -> [String] {
        var out = ["hi"]
        for t in list.map({ $0.lowercased() })
        where t.range(of: "^[a-z][a-z0-9]{0,15}$", options: .regularExpression) != nil
            && !real.contains(t) && !out.contains(t) && out.count < 200 { out.append(t) }
        return out
    }

    func isHiHost(_ host: String?) -> Bool {
        guard let parts = host?.lowercased().split(separator: "."), parts.count > 1 else { return false }
        return tlds.contains(String(parts.last!))
    }

    /// Whether a name's ending is unknown, so that it may be a new ending of hi.
    func mayBeHiHost(_ host: String?) -> Bool {
        guard let host, !isHiHost(host), let dot = host.lastIndex(of: "."), dot > host.startIndex else { return false }
        let t = host[host.index(after: dot)...].lowercased()
        return t.range(of: "^[a-z][a-z0-9]{0,15}$", options: .regularExpression) != nil && !real.contains(t)
    }

    /// hi://name/path, as shown to the user, for the http address the web view uses.
    func show(_ url: URL) -> String {
        url.scheme == "http" && isHiHost(url.host) ? "hi" + url.absoluteString.dropFirst(4) : url.absoluteString
    }

    // MARK: connection to the central server

    private func server() -> NWConnection {
        let tls = NWProtocolTLS.Options()
        let authority = self.authority
        sec_protocol_options_set_verify_block(tls.securityProtocolOptions, { _, trust, done in
            let t = sec_trust_copy_ref(trust).takeRetainedValue()
            // Only our own authority counts, and it signs nothing but the central
            // server, so a valid chain identifies it. (Apple's policy for web
            // servers also rejects certificates that last longer than 825 days.)
            SecTrustSetPolicies(t, SecPolicyCreateBasicX509())
            SecTrustSetAnchorCertificates(t, [authority] as CFArray)
            SecTrustSetAnchorCertificatesOnly(t, true)
            done(SecTrustEvaluateWithError(t, nil))
        }, queue)
        return NWConnection(host: NWEndpoint.Host(Hi.host), port: NWEndpoint.Port(rawValue: Hi.port)!,
                            using: NWParameters(tls: tls))
    }

    /// Fetches the list of endings and says whether it changed.
    func refresh(_ done: @escaping (Bool) -> Void) {
        let c = server()
        var data = Data(), finished = false
        func finish() {
            if finished { return }
            finished = true
            c.cancel()
            struct List: Decodable { let tlds: [String] }
            var list: [String] = []
            if data.starts(with: Data("HTTP/1.".utf8)), data.dropFirst(8).starts(with: Data(" 200".utf8)),
               let gap = data.range(of: Data("\r\n\r\n".utf8)),
               let l = try? JSONDecoder().decode(List.self, from: Data(data[gap.upperBound...])) { list = l.tlds }
            DispatchQueue.main.async {
                let now = self.clean(list)
                if list.isEmpty || now == self.tlds { return done(false) }
                self.tlds = now
                UserDefaults.standard.set(now, forKey: "tlds")
                done(true)
            }
        }
        func read() {
            c.receive(minimumIncompleteLength: 1, maximumLength: 65536) { d, _, end, err in
                if let d { data.append(d) }
                if end || err != nil || data.count > 65536 { finish() } else { read() }
            }
        }
        c.stateUpdateHandler = { if case .failed = $0 { finish() } }
        c.start(queue: queue)
        c.send(content: Data("GET /_hi/tlds HTTP/1.0\r\nHost: \(Hi.host)\r\n\r\n".utf8), completion: .contentProcessed { _ in })
        read()
        queue.asyncAfter(deadline: .now() + 15) { finish() }
    }

    // MARK: relay: bytes in, the same bytes out over TLS

    /// Starts the relay, replacing an old one: iOS closes it while the app sleeps.
    func startRelay(_ ready: @escaping (ProxyConfiguration) -> Void) {
        listener?.cancel()
        let p = NWParameters.tcp
        p.requiredLocalEndpoint = .hostPort(host: .ipv4(.loopback), port: .any)
        guard let l = try? NWListener(using: p) else { return }
        listener = l
        l.newConnectionHandler = { [weak self] c in self?.relay(c) }
        l.stateUpdateHandler = { [weak l, weak self] state in
            guard case .ready = state, let port = l?.port else { return }
            DispatchQueue.main.async {
                guard let self else { return }
                let c = ProxyConfiguration(httpCONNECTProxy: .hostPort(host: .ipv4(.loopback), port: port))
                ready(self.matching(c))
            }
        }
        l.start(queue: queue)
    }

    /// Limits a proxy to hi names, so that nothing else goes through the relay.
    func matching(_ c: ProxyConfiguration) -> ProxyConfiguration {
        var c = c
        c.matchDomains = tlds
        return c
    }

    private func relay(_ c: NWConnection) {
        let s = server()
        let close = { c.cancel(); s.cancel() }
        for x in [c, s] {
            x.stateUpdateHandler = {
                switch $0 {
                case .failed, .waiting: close()
                default: break
                }
            }
            x.start(queue: queue)
        }
        pump(c, s, close)
        pump(s, c, close)
    }

    private func pump(_ from: NWConnection, _ to: NWConnection, _ close: @escaping () -> Void) {
        from.receive(minimumIncompleteLength: 1, maximumLength: 65536) { data, _, end, err in
            let next = { if end || err != nil { close() } else { self.pump(from, to, close) } }
            guard let data, !data.isEmpty else { return next() }
            to.send(content: data, completion: .contentProcessed { $0 == nil ? next() : close() })
        }
    }
}
