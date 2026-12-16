/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

"use strict";

/*
 * hi:// support.
 *
 * hi is HTTP spoken to one central server over TLS. Opening hi://name.hi/path
 * creates a normal HTTP channel for http://name.hi/path whose originalURI is
 * the hi address, so pages get a hi:// origin, while the proxy filter below
 * sends every request for a hi domain to the central server. Nothing for these
 * domains ever goes to DNS or over plain HTTP.
 */

const { classes: Cc, interfaces: Ci, utils: Cu, results: Cr } = Components;

Cu.import("resource://gre/modules/XPCOMUtils.jsm");
Cu.import("resource://gre/modules/Services.jsm");

const PREF_HOST = "network.hi.server.host";
const PREF_PORT = "network.hi.server.port";
const DEFAULT_HOST = "64.181.238.236";
const DEFAULT_PORT = 8477;
const TLD = /\.(hi|wd|qqq)$/i;

// The hi authority. It is name-constrained to the central server's address, so
// trusting it does not let it vouch for any other site.
const CA_BASE64 = "@CA_BASE64@";

function isHiURI(uri) {
  try {
    return (uri.schemeIs("http") || uri.schemeIs("hi")) && TLD.test(uri.host);
  } catch (e) {
    return false;
  }
}

function newStandardURL(spec, charset, base) {
  let url = Cc["@mozilla.org/network/standard-url;1"].createInstance(Ci.nsIStandardURL);
  url.init(Ci.nsIStandardURL.URLTYPE_AUTHORITY, 80, spec, charset, base);
  return url.QueryInterface(Ci.nsIURI);
}

function withScheme(uri, scheme) {
  let spec = scheme + uri.spec.substring(uri.scheme.length);
  return scheme == "hi" ? newStandardURL(spec, uri.originCharset, null)
                        : Services.io.newURI(spec, uri.originCharset, null);
}

// A single service; it also installs the proxy filter and observer at startup.
function HiProtocol() {
  this._pps = Cc["@mozilla.org/network/protocol-proxy-service;1"]
                .getService(Ci.nsIProtocolProxyService);
  this._pps.registerFilter(this, 0);
  Services.obs.addObserver(this, "http-on-modify-request", false);
}

HiProtocol.prototype = {
  classID: Components.ID("{6d1f6f0e-9f0b-4c53-8a3e-0d6a7c1b84f1}"),
  QueryInterface: XPCOMUtils.generateQI([Ci.nsIProtocolHandler, Ci.nsIProtocolProxyFilter,
                                         Ci.nsIObserver, Ci.nsIChannelEventSink,
                                         Ci.nsISupportsWeakReference]),

  // nsIProtocolHandler
  scheme: "hi",
  defaultPort: 80,
  protocolFlags: Ci.nsIProtocolHandler.URI_STD |
                 Ci.nsIProtocolHandler.ALLOWS_PROXY |
                 Ci.nsIProtocolHandler.ALLOWS_PROXY_HTTP |
                 Ci.nsIProtocolHandler.URI_LOADABLE_BY_ANYONE,

  allowPort: function(port, scheme) {
    return false;
  },

  newURI: function(spec, charset, base) {
    return newStandardURL(spec, charset, base);
  },

  newChannel2: function(uri, loadInfo) {
    if (!isHiURI(uri)) {
      // Never let hi://example.com fall through to the ordinary web.
      throw Components.Exception("not a hi domain", Cr.NS_ERROR_UNKNOWN_HOST);
    }
    let channel = Services.io.newChannelFromURIWithLoadInfo(withScheme(uri, "http"), loadInfo);
    channel.originalURI = uri;
    return channel;
  },

  newChannel: function(uri) {
    return this.newChannel2(uri, null);
  },

  // nsIProtocolProxyFilter
  applyFilter: function(service, uri, proxy) {
    let host;
    try {
      host = uri.host;
    } catch (e) {
      return proxy;
    }
    if (!TLD.test(host)) {
      return proxy;
    }
    return service.newProxyInfo("https", this._host, this._port,
                                Ci.nsIProxyInfo.TRANSPARENT_PROXY_RESOLVES_HOST, 0, null);
  },

  get _host() {
    return Services.prefs.getPrefType(PREF_HOST) ? Services.prefs.getCharPref(PREF_HOST) : DEFAULT_HOST;
  },

  get _port() {
    return Services.prefs.getPrefType(PREF_PORT) ? Services.prefs.getIntPref(PREF_PORT) : DEFAULT_PORT;
  },

  // nsIObserver
  observe: function(subject, topic, data) {
    switch (topic) {
      case "profile-after-change":
        this._trustAuthority();
        break;
      case "http-on-modify-request":
        this._present(subject.QueryInterface(Ci.nsIChannel));
        break;
    }
  },

  // nsIChannelEventSink, a global one. It runs before a page's own cross-origin
  // checks, so a site that redirects within itself stays same-origin.
  asyncOnChannelRedirect: function(oldChannel, newChannel, flags, callback) {
    this._present(newChannel);
    callback.onRedirectVerifyCallback(Cr.NS_OK);
  },

  // Make a channel for a hi domain show up as its hi:// address. This also
  // covers redirects and addresses typed with http:// or no scheme.
  _present: function(channel) {
    if (isHiURI(channel.URI)) {
      channel.originalURI = withScheme(channel.URI, "hi");
      channel.loadFlags &= ~Ci.nsIChannel.LOAD_REPLACE;
    }
  },

  _trustAuthority: function() {
    try {
      let db = Cc["@mozilla.org/security/x509certdb;1"].getService(Ci.nsIX509CertDB);
      db.addCertFromBase64(CA_BASE64, "C,,", "hi network root");
    } catch (e) {
      Cu.reportError("hi: could not install the network certificate: " + e);
    }
  },
};

this.NSGetFactory = XPCOMUtils.generateNSGetFactory([HiProtocol]);
