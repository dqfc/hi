package network.hi.browser;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.graphics.Bitmap;
import android.net.Uri;
import android.os.Bundle;
import android.view.View;
import android.view.inputmethod.InputMethodManager;
import android.webkit.ValueCallback;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.EditText;
import android.widget.PopupMenu;
import android.widget.ProgressBar;
import android.widget.Toast;

import androidx.webkit.ProxyConfig;
import androidx.webkit.ProxyController;
import androidx.webkit.WebViewFeature;

import java.net.HttpURLConnection;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Proxy;
import java.net.URL;

public class MainActivity extends Activity {
    static final String HOME = "http://search.hi/";
    private static final int PICK = 1;
    private static Hi hi; // the relay outlives a recreated activity

    WebView web;
    private EditText address;
    private ProgressBar progress;
    private ValueCallback<Uri[]> picked;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        setContentView(R.layout.main);
        web = findViewById(R.id.web);
        address = findViewById(R.id.address);
        progress = findViewById(R.id.progress);
        if (!WebViewFeature.isFeatureSupported(WebViewFeature.PROXY_OVERRIDE)
                || !WebViewFeature.isFeatureSupported(WebViewFeature.PROXY_OVERRIDE_REVERSE_BYPASS)) {
            stop("Please update \"Android System WebView\" (and Chrome) in the Play Store, then open Hi Browser again.");
            return;
        }
        try {
            if (hi == null) hi = new Hi(getApplicationContext());
        } catch (Exception e) {
            stop("Hi Browser could not start: " + e);
            return;
        }

        WebSettings s = web.getSettings();
        s.setJavaScriptEnabled(true);
        s.setDomStorageEnabled(true);
        s.setUseWideViewPort(true);
        s.setLoadWithOverviewMode(true);
        s.setBuiltInZoomControls(true);
        s.setDisplayZoomControls(false);
        s.setAllowFileAccess(false);
        s.setAllowContentAccess(false);
        web.setWebViewClient(new Client());
        web.setWebChromeClient(new Chrome());
        web.setDownloadListener((url, agent, disposition, type, length) -> {
            if (hi.isHiHost(Uri.parse(url).getHost()))
                Toast.makeText(this, "Downloads from hi sites are not supported yet.", Toast.LENGTH_LONG).show();
            else if (url.startsWith("http")) outside(url);
        });

        address.setOnEditorActionListener((v, id, ev) -> {
            ((InputMethodManager) getSystemService(INPUT_METHOD_SERVICE)).hideSoftInputFromWindow(v.getWindowToken(), 0);
            web.requestFocus();
            open(v.getText().toString());
            return true;
        });
        findViewById(R.id.back).setOnClickListener(v -> { if (web.canGoBack()) web.goBack(); });
        findViewById(R.id.reload).setOnClickListener(v -> web.reload());
        findViewById(R.id.menu).setOnClickListener(this::menu);

        String first = getIntent().getDataString();
        route(() -> {
            if (saved == null || web.restoreState(saved) == null) open(first != null ? first : HOME);
        });
        new Thread(() -> { if (hi.refresh()) runOnUiThread(() -> route(() -> { })); }).start();
    }

    private void stop(String why) {
        new AlertDialog.Builder(this).setMessage(why).setCancelable(false)
                .setPositiveButton("Close", (d, w) -> finish()).show();
    }

    /** Sends hi names, and nothing else, through the relay. */
    private void route(Runnable then) {
        ProxyConfig.Builder b = new ProxyConfig.Builder()
                .addProxyRule("http://127.0.0.1:" + hi.relayPort()).setReverseBypassEnabled(true);
        for (String t : hi.tlds()) b.addBypassRule("*." + t);
        ProxyController.getInstance().setProxyOverride(b.build(), this::runOnUiThread, then);
    }

    /** Opens what was typed, or an address from a link. */
    void open(String typed) {
        String text = typed.trim();
        if (text.isEmpty()) return;
        boolean scheme = text.matches("(?i)(hi|https?)://.*");
        if (!scheme && (text.contains(" ") || !text.matches("[^/]+\\.[A-Za-z][^./]*(/.*)?"))) {
            web.loadUrl(HOME + "search?q=" + Uri.encode(text));
            return;
        }
        String rest = scheme ? text.substring(text.indexOf("://") + 3) : text;
        String host = Uri.parse("http://" + rest).getHost();
        boolean ordinary = scheme && !text.regionMatches(true, 0, "hi:", 0, 3);
        if (ordinary && !(text.regionMatches(true, 0, "http:", 0, 5) && hi.mayBeHiHost(host))) {
            web.loadUrl(hi.isHiHost(host) ? "http://" + rest : text);
            return;
        }
        if (hi.isHiHost(host)) {
            web.loadUrl("http://" + rest);
            return;
        }
        // Perhaps an ending that was added since the list was fetched.
        new Thread(() -> {
            boolean changed = hi.refresh();
            runOnUiThread(() -> {
                Runnable go = () -> {
                    if (hi.isHiHost(host)) web.loadUrl("http://" + rest);
                    else if (ordinary) web.loadUrl(text);
                    else if (!scheme) web.loadUrl("https://" + rest);
                    else Toast.makeText(this, host + " is not a hi address.", Toast.LENGTH_LONG).show();
                };
                if (changed) route(go); else go.run();
            });
        }).start();
    }

    private void menu(View at) {
        PopupMenu m = new PopupMenu(this, at);
        String[] names = {"Search", "Forum", "Whois", "My Account"}, hosts = {"search", "forum", "whois", "accounts"};
        for (int i = 0; i < names.length; i++) m.getMenu().add(0, i, i, names[i]);
        m.getMenu().add(0, 10, 10, "Forward").setEnabled(web.canGoForward());
        m.getMenu().add(0, 11, 11, "Share address");
        m.setOnMenuItemClickListener(i -> {
            if (i.getItemId() == 10) web.goForward();
            else if (i.getItemId() == 11) {
                if (web.getUrl() != null) startActivity(Intent.createChooser(new Intent(Intent.ACTION_SEND)
                        .setType("text/plain").putExtra(Intent.EXTRA_TEXT, hi.show(web.getUrl())), null));
            } else web.loadUrl("http://" + hosts[i.getItemId()] + ".hi/");
            return true;
        });
        m.show();
    }

    private void outside(String url) {
        try {
            startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url)).addCategory(Intent.CATEGORY_BROWSABLE));
        } catch (ActivityNotFoundException | SecurityException e) {
            Toast.makeText(this, "No app can open this link.", Toast.LENGTH_SHORT).show();
        }
    }

    private class Client extends WebViewClient {
        @Override
        public boolean shouldOverrideUrlLoading(WebView v, WebResourceRequest r) {
            String url = r.getUrl().toString(), scheme = String.valueOf(r.getUrl().getScheme());
            if (scheme.equals("http") || scheme.equals("https")) return false;
            if (scheme.equals("hi")) {
                if (r.isForMainFrame()) open(url);
                return true;
            }
            if (r.hasGesture() && (scheme.equals("mailto") || scheme.equals("tel"))) outside(url);
            return true;
        }

        /** Pictures, styles and scripts that a page names by hi:// address. */
        @Override
        public WebResourceResponse shouldInterceptRequest(WebView v, WebResourceRequest r) {
            if (!"hi".equals(r.getUrl().getScheme()) || !hi.isHiHost(r.getUrl().getHost())) return null;
            try {
                Proxy relay = new Proxy(Proxy.Type.HTTP,
                        new InetSocketAddress(InetAddress.getByAddress(new byte[]{127, 0, 0, 1}), hi.relayPort()));
                HttpURLConnection c = (HttpURLConnection) new URL("http" + r.getUrl().toString().substring(2)).openConnection(relay);
                c.setConnectTimeout(15000);
                c.setReadTimeout(30000);
                c.setInstanceFollowRedirects(false);
                if (c.getResponseCode() != 200) return null;
                String type = c.getContentType() == null ? "application/octet-stream" : c.getContentType();
                return new WebResourceResponse(type.split(";")[0].trim(), null, c.getInputStream());
            } catch (Exception e) {
                return null;
            }
        }

        @Override
        public void onPageStarted(WebView v, String url, Bitmap icon) {
            if (!address.hasFocus()) address.setText(hi.show(url));
        }

        @Override
        public void doUpdateVisitedHistory(WebView v, String url, boolean reload) {
            if (!address.hasFocus()) address.setText(hi.show(url));
        }
    }

    private class Chrome extends WebChromeClient {
        @Override
        public void onProgressChanged(WebView v, int p) {
            progress.setProgress(p);
            progress.setVisibility(p < 100 ? View.VISIBLE : View.INVISIBLE);
        }

        @Override
        public boolean onShowFileChooser(WebView v, ValueCallback<Uri[]> done, FileChooserParams p) {
            if (picked != null) picked.onReceiveValue(null);
            picked = done;
            try {
                startActivityForResult(p.createIntent(), PICK);
            } catch (ActivityNotFoundException e) {
                picked = null;
                return false;
            }
            return true;
        }
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        if (request == PICK && picked != null) {
            picked.onReceiveValue(WebChromeClient.FileChooserParams.parseResult(result, data));
            picked = null;
        }
    }

    @Override
    protected void onNewIntent(Intent i) {
        super.onNewIntent(i);
        if (i.getDataString() != null && hi != null) open(i.getDataString());
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        web.saveState(out);
    }

    @Override
    public void onBackPressed() {
        if (web.canGoBack()) web.goBack();
        else super.onBackPressed();
    }
}
