package network.hi.browser;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.os.Message;
import android.text.Editable;
import android.text.TextUtils;
import android.text.TextWatcher;
import android.text.format.DateUtils;
import android.view.ContextMenu;
import android.view.Gravity;
import android.view.Menu;
import android.view.View;
import android.view.ViewGroup;
import android.view.inputmethod.InputMethodManager;
import android.webkit.ValueCallback;
import android.webkit.WebBackForwardList;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.BaseAdapter;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.PopupMenu;
import android.widget.ProgressBar;
import android.widget.TextView;
import android.widget.Toast;

import androidx.webkit.ProxyConfig;
import androidx.webkit.ProxyController;
import androidx.webkit.WebViewFeature;

import org.json.JSONArray;
import org.json.JSONException;

import java.net.HttpURLConnection;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Proxy;
import java.net.URL;
import java.util.ArrayList;
import java.util.List;

public class MainActivity extends Activity {
    static final String HOME = "http://search.hi/";
    private static final int PICK = 1;
    private static Hi hi; // the relay outlives a recreated activity

    /** One page with its own back and forward list. */
    static final class Tab {
        WebView web;
        /** The address to open once the tab is shown and the relay is ready. */
        String pending;
        /** The tab whose link opened this one: back from its first page returns there. */
        Tab parent;
        boolean desktop, failed;
    }

    final List<Tab> tabs = new ArrayList<>();
    Tab current;
    WebView web; // the current tab's
    Places history, bookmarks;

    private EditText address;
    private ProgressBar progress;
    private FrameLayout page;
    private Button back, forward, tabsButton;
    private View findBar;
    private EditText findText;
    private TextView findCount;
    private boolean routed;
    private String mobileAgent;
    private ValueCallback<Uri[]> picked;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        setContentView(R.layout.main);
        address = findViewById(R.id.address);
        progress = findViewById(R.id.progress);
        page = findViewById(R.id.page);
        back = findViewById(R.id.back);
        forward = findViewById(R.id.forward);
        tabsButton = findViewById(R.id.tabs);
        findBar = findViewById(R.id.find);
        findText = findViewById(R.id.find_text);
        findCount = findViewById(R.id.find_count);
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
        history = new Places(this, "history", 2000);
        bookmarks = new Places(this, "bookmarks", 2000);
        mobileAgent = WebSettings.getDefaultUserAgent(this);

        address.setOnEditorActionListener((v, id, ev) -> {
            hideKeyboard(v);
            web.requestFocus();
            open(v.getText().toString());
            return true;
        });
        address.setOnFocusChangeListener((v, focused) -> {
            findViewById(R.id.bottom).setVisibility(focused ? View.GONE : View.VISIBLE);
            if (!focused) showState();
        });
        findViewById(R.id.reload).setOnClickListener(v -> {
            if (progress.getVisibility() == View.VISIBLE) web.stopLoading(); else reload(current);
        });
        back.setOnClickListener(v -> goBack());
        forward.setOnClickListener(v -> { if (web.canGoForward()) web.goForward(); });
        back.setOnLongClickListener(v -> { steps(v, -1); return true; });
        forward.setOnLongClickListener(v -> { steps(v, 1); return true; });
        findViewById(R.id.share).setOnClickListener(v -> { if (web.getUrl() != null) share(hi.show(web.getUrl())); });
        tabsButton.setOnClickListener(v -> showTabs());
        tabsButton.setOnLongClickListener(v -> {
            PopupMenu m = new PopupMenu(this, v);
            m.getMenu().add(0, 1, 1, "New tab");
            m.getMenu().add(0, 2, 2, "Close tab");
            m.setOnMenuItemClickListener(i -> {
                if (i.getItemId() == 1) newTab(HOME, true); else close(current);
                return true;
            });
            m.show();
            return true;
        });
        findViewById(R.id.menu).setOnClickListener(this::menu);
        setUpFind();

        // The tabs of the last time, loaded as each is shown; an address the app was opened with in a new one.
        SharedPreferences p = getPreferences(MODE_PRIVATE);
        try {
            JSONArray a = new JSONArray(p.getString("tabs", "[]"));
            for (int i = 0; i < a.length(); i++) addTab(null).pending = a.getString(i);
        } catch (JSONException ignored) {
        }
        String first = getIntent().getDataString();
        boolean restored = !tabs.isEmpty();
        if (!restored || first != null) addTab(null).pending = first != null ? first : HOME;
        int i = restored && first == null ? p.getInt("tab", 0) : tabs.size() - 1;
        select(tabs.get(Math.max(0, Math.min(i, tabs.size() - 1))));
        route(() -> {
            routed = true;
            if (current.pending != null) select(current);
        });
        new Thread(() -> { if (hi.refresh()) runOnUiThread(() -> route(() -> { })); }).start();
    }

    private void stop(String why) {
        new AlertDialog.Builder(this).setMessage(why).setCancelable(false)
                .setPositiveButton("Close", (d, w) -> finish()).show();
    }

    /** Sends hi names, and nothing else, through the relay. It applies to every tab. */
    private void route(Runnable then) {
        ProxyConfig.Builder b = new ProxyConfig.Builder()
                .addProxyRule("http://127.0.0.1:" + hi.relayPort()).setReverseBypassEnabled(true);
        for (String t : hi.tlds()) b.addBypassRule("*." + t);
        ProxyController.getInstance().setProxyOverride(b.build(), this::runOnUiThread, then);
    }

    private void hideKeyboard(View v) {
        ((InputMethodManager) getSystemService(INPUT_METHOD_SERVICE)).hideSoftInputFromWindow(v.getWindowToken(), 0);
    }

    // tabs

    private Tab addTab(Tab after) {
        Tab t = new Tab();
        WebView w = new WebView(this);
        t.web = w;
        WebSettings s = w.getSettings();
        s.setJavaScriptEnabled(true);
        s.setDomStorageEnabled(true);
        s.setUseWideViewPort(true);
        s.setLoadWithOverviewMode(true);
        s.setBuiltInZoomControls(true);
        s.setDisplayZoomControls(false);
        s.setAllowFileAccess(false);
        s.setAllowContentAccess(false);
        s.setSupportMultipleWindows(true);
        s.setJavaScriptCanOpenWindowsAutomatically(true);
        w.setWebViewClient(new Client(t));
        w.setWebChromeClient(new Chrome(t));
        w.setDownloadListener((url, agent, disposition, type, length) -> {
            if (hi.isHiHost(Uri.parse(url).getHost()))
                Toast.makeText(this, "Downloads from hi sites are not supported yet.", Toast.LENGTH_LONG).show();
            else if (url.startsWith("http")) outside(url);
        });
        w.setFindListener((at, count, done) -> {
            if (t == current) findCount.setText(count == 0 ? (findText.length() == 0 ? "" : "0/0") : (at + 1) + "/" + count);
        });
        registerForContextMenu(w);
        int i = after == null ? -1 : tabs.indexOf(after);
        tabs.add(i < 0 ? tabs.size() : i + 1, t);
        return t;
    }

    void select(Tab t) {
        if (current != t) {
            if (current != null) page.removeView(current.web);
            closeFind();
            current = t;
            web = t.web;
            page.addView(t.web, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }
        if (t.pending != null && routed) {
            String p = t.pending;
            t.pending = null;
            open(p, t);
        }
        showState();
        save();
    }

    /** Opens an address in a new tab after the current one, shown at once or left in the background. */
    Tab newTab(String text, boolean show) {
        Tab t = addTab(current);
        t.pending = text;
        if (show) select(t);
        else {
            showState();
            save();
            Toast.makeText(this, "Opened in a new tab", Toast.LENGTH_SHORT).show();
        }
        return t;
    }

    void close(Tab t) {
        int i = tabs.indexOf(t);
        if (i < 0) return;
        tabs.remove(i);
        for (Tab o : tabs) if (o.parent == t) o.parent = null;
        if (t == current) {
            page.removeView(t.web);
            current = null;
        }
        t.web.stopLoading();
        t.web.destroy();
        if (tabs.isEmpty()) newTab(HOME, true);
        else if (current == null) select(t.parent != null && tabs.contains(t.parent) ? t.parent : tabs.get(Math.min(i, tabs.size() - 1)));
        else {
            showState();
            save();
        }
    }

    String addressOf(Tab t) {
        String u = t.web.getUrl();
        return u != null ? hi.show(u) : t.pending != null ? t.pending : "";
    }

    String titleOf(Tab t) {
        String s = t.web.getTitle(), a = addressOf(t);
        // Before a page has a title, WebView gives its address.
        if (s != null && !s.isEmpty() && !s.equals(t.web.getUrl())) return s;
        return a.isEmpty() ? "New tab" : a;
    }

    /** Remembers the open tabs for the next launch. */
    private void save() {
        JSONArray a = new JSONArray();
        for (Tab t : tabs) a.put(addressOf(t).isEmpty() ? HOME : addressOf(t));
        getPreferences(MODE_PRIVATE).edit().putString("tabs", a.toString()).putInt("tab", Math.max(0, tabs.indexOf(current))).apply();
    }

    private void showState() {
        if (current == null) return;
        back.setEnabled(web.canGoBack() || (current.parent != null && tabs.contains(current.parent)));
        forward.setEnabled(web.canGoForward());
        tabsButton.setText(tabs.size() < 100 ? String.valueOf(tabs.size()) : "99+");
        if (!address.hasFocus()) address.setText(addressOf(current));
    }

    private void goBack() {
        if (web.canGoBack()) web.goBack();
        else if (current.parent != null && tabs.contains(current.parent)) close(current);
    }

    /** The pages a long press on back (-1) or forward (1) offers. */
    private void steps(View at, int way) {
        WebBackForwardList list = web.copyBackForwardList();
        int now = list.getCurrentIndex();
        PopupMenu m = new PopupMenu(this, at);
        for (int i = now + way, n = 0; i >= 0 && i < list.getSize() && n < 20; i += way, n++) {
            String title = list.getItemAtIndex(i).getTitle(), url = hi.show(list.getItemAtIndex(i).getUrl());
            m.getMenu().add(0, i - now, n, title == null || title.isEmpty() ? url : title);
        }
        if (m.getMenu().size() == 0) return;
        m.setOnMenuItemClickListener(i -> {
            web.goBackOrForward(i.getItemId());
            return true;
        });
        m.show();
    }

    // opening

    private void load(String url, Tab t) {
        t.web.loadUrl(url);
    }

    private void reload(Tab t) {
        // After a failed first load there is nothing to reload.
        if (t.web.getUrl() == null) open(t == current ? address.getText().toString() : HOME, t);
        else t.web.reload();
    }

    /** Opens what was typed, or an address from a link, in the current tab. */
    void open(String typed) {
        open(typed, current);
    }

    private void open(String typed, Tab t) {
        String text = typed.trim();
        if (text.isEmpty()) return;
        if (!routed) {
            t.pending = text;
            return;
        }
        boolean scheme = text.matches("(?i)(hi|https?)://.*");
        if (!scheme && (text.contains(" ") || !text.matches("[^/]+\\.[A-Za-z][^./]*(/.*)?"))) {
            load(HOME + "search?q=" + Uri.encode(text), t);
            return;
        }
        String rest = scheme ? text.substring(text.indexOf("://") + 3) : text;
        String host = Uri.parse("http://" + rest).getHost();
        boolean ordinary = scheme && !text.regionMatches(true, 0, "hi:", 0, 3);
        if (ordinary && !(text.regionMatches(true, 0, "http:", 0, 5) && hi.mayBeHiHost(host))) {
            load(hi.isHiHost(host) ? "http://" + rest : text, t);
            return;
        }
        if (hi.isHiHost(host)) {
            load("http://" + rest, t);
            return;
        }
        // Perhaps an ending that was added since the list was fetched.
        new Thread(() -> {
            boolean changed = hi.refresh();
            runOnUiThread(() -> {
                if (!tabs.contains(t)) return;
                Runnable go = () -> {
                    if (hi.isHiHost(host)) load("http://" + rest, t);
                    else if (ordinary) load(text, t);
                    else if (!scheme) load("https://" + rest, t);
                    else Toast.makeText(this, host + " is not a hi address.", Toast.LENGTH_LONG).show();
                };
                if (changed) route(go); else go.run();
            });
        }).start();
    }

    // menus and lists

    private void menu(View at) {
        PopupMenu m = new PopupMenu(this, at);
        Menu x = m.getMenu();
        String url = web.getUrl() == null ? null : hi.show(web.getUrl());
        boolean marked = url != null && bookmarks.contains(url);
        x.add(0, 1, 1, "New tab");
        x.add(0, 2, 2, "Bookmarks");
        x.add(0, 3, 3, "History");
        x.add(1, 4, 4, marked ? "Remove bookmark" : "Add bookmark").setEnabled(url != null);
        x.add(1, 5, 5, "Find on page").setEnabled(url != null);
        x.add(1, 6, 6, "Desktop site").setCheckable(true).setChecked(current.desktop);
        String[] names = {"Search", "Forum", "Whois", "My Account"}, hosts = {"search", "forum", "whois", "accounts"};
        for (int i = 0; i < names.length; i++) x.add(2, 10 + i, 10 + i, names[i]);
        m.setOnMenuItemClickListener(i -> {
            int id = i.getItemId();
            if (id == 1) newTab(HOME, true);
            else if (id == 2) showPlaces("Bookmarks", bookmarks, false);
            else if (id == 3) showPlaces("History", history, true);
            else if (id == 4) {
                if (marked) bookmarks.remove(url); else bookmarks.add(url, titleOf(current));
                Toast.makeText(this, marked ? "Bookmark removed" : "Bookmarked", Toast.LENGTH_SHORT).show();
            } else if (id == 5) openFind();
            else if (id == 6) {
                current.desktop = !current.desktop;
                // A desktop browser's name, so that sites send their full pages.
                web.getSettings().setUserAgentString(current.desktop
                        ? mobileAgent.replaceFirst("\\([^)]*\\)", "(X11; Linux x86_64)").replace(" Mobile", "") : null);
                reload(current);
            } else open("hi://" + hosts[id - 10] + ".hi/");
            return true;
        });
        m.show();
    }

    private void share(String text) {
        startActivity(Intent.createChooser(new Intent(Intent.ACTION_SEND).setType("text/plain").putExtra(Intent.EXTRA_TEXT, text), null));
    }

    private void copy(String text) {
        ((ClipboardManager) getSystemService(CLIPBOARD_SERVICE)).setPrimaryClip(ClipData.newPlainText("address", text));
        Toast.makeText(this, "Link copied", Toast.LENGTH_SHORT).show();
    }

    private int dp(int n) {
        return Math.round(n * getResources().getDisplayMetrics().density);
    }

    /** A row of a list: a title, an address under it and a button that removes it. */
    private View row(String title, String sub, boolean chosen, String removeLabel, Runnable remove) {
        LinearLayout r = new LinearLayout(this);
        r.setGravity(Gravity.CENTER_VERTICAL);
        r.setPadding(dp(16), dp(6), dp(4), dp(6));
        LinearLayout text = new LinearLayout(this);
        text.setOrientation(LinearLayout.VERTICAL);
        TextView a = new TextView(this), b = new TextView(this);
        a.setText(title);
        a.setTextSize(16);
        a.setTextColor(chosen ? 0xff1f6f78 : 0xff202020);
        if (chosen) a.setTypeface(Typeface.DEFAULT_BOLD);
        b.setText(sub);
        b.setTextSize(13);
        b.setTextColor(0xff707070);
        for (TextView v : new TextView[]{a, b}) {
            v.setSingleLine(true);
            v.setEllipsize(TextUtils.TruncateAt.END);
            text.addView(v);
        }
        r.addView(text, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        Button x = new Button(this, null, android.R.attr.buttonBarButtonStyle);
        x.setText("\u2715");
        x.setContentDescription(removeLabel);
        x.setFocusable(false); // or the list would not get taps on the row
        x.setOnClickListener(v -> remove.run());
        r.addView(x, new LinearLayout.LayoutParams(dp(48), dp(48)));
        return r;
    }

    private void showTabs() {
        ListView list = new ListView(this);
        AlertDialog d = new AlertDialog.Builder(this).setTitle("Tabs").setView(list)
                .setPositiveButton("New tab", (x, w) -> newTab(HOME, true))
                .setNeutralButton("Close all", (x, w) -> new AlertDialog.Builder(this)
                        .setMessage("Close all " + tabs.size() + " tabs?")
                        .setPositiveButton("Close all", (y, z) -> { for (Tab t : new ArrayList<>(tabs)) close(t); })
                        .setNegativeButton("Cancel", null).show())
                .setNegativeButton("Done", null).create();
        list.setAdapter(new BaseAdapter() {
            public int getCount() { return tabs.size(); }
            public Object getItem(int i) { return tabs.get(i); }
            public long getItemId(int i) { return i; }
            public View getView(int i, View old, ViewGroup parent) {
                Tab t = tabs.get(i);
                return row(titleOf(t), addressOf(t), t == current, "Close tab", () -> {
                    boolean last = tabs.size() == 1;
                    close(t);
                    if (last) d.dismiss(); else notifyDataSetChanged();
                });
            }
        });
        list.setOnItemClickListener((p, v, i, id) -> {
            select(tabs.get(i));
            d.dismiss();
        });
        d.show();
        list.setSelection(tabs.indexOf(current));
    }

    /** Bookmarks or history, with search. A long press offers a new tab. */
    private void showPlaces(String title, Places places, boolean times) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        EditText search = new EditText(this);
        search.setHint("Search " + title.toLowerCase());
        search.setSingleLine(true);
        box.setPadding(dp(12), dp(4), dp(12), 0);
        box.addView(search);
        ListView list = new ListView(this);
        box.addView(list, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        TextView empty = new TextView(this);
        empty.setText(times ? "No history" : "No bookmarks");
        empty.setPadding(dp(16), dp(24), dp(16), dp(24));
        empty.setGravity(Gravity.CENTER);
        box.addView(empty);
        list.setEmptyView(empty);
        List<Places.Place> shown = new ArrayList<>();
        AlertDialog.Builder b = new AlertDialog.Builder(this).setTitle(title).setView(box).setNegativeButton("Done", null);
        BaseAdapter ad = new BaseAdapter() {
            public int getCount() { return shown.size(); }
            public Object getItem(int i) { return shown.get(i); }
            public long getItemId(int i) { return i; }
            public View getView(int i, View old, ViewGroup parent) {
                Places.Place p = shown.get(i);
                String sub = times ? DateUtils.getRelativeTimeSpanString(p.time) + " \u00b7 " + p.url : p.url;
                return row(p.title.isEmpty() ? p.url : p.title, sub, false, "Delete", () -> {
                    places.remove(p.url);
                    shown.remove(p);
                    notifyDataSetChanged();
                });
            }
        };
        Runnable filter = () -> {
            String f = search.getText().toString().trim().toLowerCase();
            shown.clear();
            for (Places.Place p : places.all)
                if (f.isEmpty() || p.url.toLowerCase().contains(f) || p.title.toLowerCase().contains(f)) shown.add(p);
            empty.setText(!f.isEmpty() ? "No results" : times ? "No history" : "No bookmarks");
            ad.notifyDataSetChanged();
        };
        search.addTextChangedListener(new TextWatcher() {
            public void beforeTextChanged(CharSequence s, int a, int c, int d) { }
            public void onTextChanged(CharSequence s, int a, int c, int d) { }
            public void afterTextChanged(Editable s) { filter.run(); }
        });
        if (times) b.setNeutralButton("Clear", (x, w) -> new AlertDialog.Builder(this).setMessage("Clear all history?")
                .setPositiveButton("Clear", (y, z) -> places.clear()).setNegativeButton("Cancel", null).show());
        AlertDialog d = b.create();
        list.setAdapter(ad);
        filter.run();
        list.setOnItemClickListener((p, v, i, id) -> {
            d.dismiss();
            open(shown.get(i).url);
        });
        list.setOnItemLongClickListener((p, v, i, id) -> {
            String url = shown.get(i).url;
            PopupMenu m = new PopupMenu(this, v);
            m.getMenu().add(0, 1, 1, "Open in new tab");
            m.getMenu().add(0, 2, 2, "Copy link");
            m.setOnMenuItemClickListener(it -> {
                if (it.getItemId() == 1) {
                    d.dismiss();
                    newTab(url, true);
                } else copy(url);
                return true;
            });
            m.show();
            return true;
        });
        d.show();
    }

    // find on page

    private void setUpFind() {
        findText.addTextChangedListener(new TextWatcher() {
            public void beforeTextChanged(CharSequence s, int a, int c, int d) { }
            public void onTextChanged(CharSequence s, int a, int c, int d) { }
            public void afterTextChanged(Editable s) {
                if (s.length() == 0) { web.clearMatches(); findCount.setText(""); } else web.findAllAsync(s.toString());
            }
        });
        findText.setOnEditorActionListener((v, id, ev) -> { web.findNext(true); return true; });
        findViewById(R.id.find_prev).setOnClickListener(v -> web.findNext(false));
        findViewById(R.id.find_next).setOnClickListener(v -> web.findNext(true));
        findViewById(R.id.find_close).setOnClickListener(v -> closeFind());
    }

    private void openFind() {
        findBar.setVisibility(View.VISIBLE);
        findText.requestFocus();
        ((InputMethodManager) getSystemService(INPUT_METHOD_SERVICE)).showSoftInput(findText, InputMethodManager.SHOW_IMPLICIT);
        if (findText.length() > 0) web.findAllAsync(findText.getText().toString());
    }

    private void closeFind() {
        if (findBar.getVisibility() != View.VISIBLE) return;
        hideKeyboard(findText);
        findBar.setVisibility(View.GONE);
        findCount.setText("");
        if (web != null) web.clearMatches();
    }

    // links

    @Override
    public void onCreateContextMenu(ContextMenu menu, View v, ContextMenu.ContextMenuInfo info) {
        if (!(v instanceof WebView)) return;
        WebView.HitTestResult r = ((WebView) v).getHitTestResult();
        String link = r.getExtra();
        if (r.getType() != WebView.HitTestResult.SRC_ANCHOR_TYPE || link == null) return;
        String scheme = String.valueOf(Uri.parse(link).getScheme());
        if (!scheme.equals("hi") && !scheme.equals("http") && !scheme.equals("https")) return;
        String shown = hi.show(link);
        menu.setHeaderTitle(shown);
        Tab from = current;
        menu.add("Open in new tab").setOnMenuItemClickListener(i -> { newTab(shown, true).parent = from; return true; });
        menu.add("Open in background").setOnMenuItemClickListener(i -> { newTab(shown, false); return true; });
        menu.add("Copy link").setOnMenuItemClickListener(i -> { copy(shown); return true; });
        menu.add("Share link").setOnMenuItemClickListener(i -> { share(shown); return true; });
    }

    private void outside(String url) {
        try {
            startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url)).addCategory(Intent.CATEGORY_BROWSABLE));
        } catch (ActivityNotFoundException | SecurityException e) {
            Toast.makeText(this, "No app can open this link.", Toast.LENGTH_SHORT).show();
        }
    }

    private class Client extends WebViewClient {
        private final Tab tab;

        Client(Tab tab) { this.tab = tab; }

        @Override
        public boolean shouldOverrideUrlLoading(WebView v, WebResourceRequest r) {
            String url = r.getUrl().toString(), scheme = String.valueOf(r.getUrl().getScheme());
            if (scheme.equals("http") || scheme.equals("https")) return false;
            if (scheme.equals("hi")) {
                if (r.isForMainFrame()) open(url, tab);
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
            tab.failed = false;
            if (tab == current) {
                if (!address.hasFocus()) address.setText(hi.show(url));
                closeFind();
            }
        }

        @Override
        public void onReceivedError(WebView v, WebResourceRequest r, WebResourceError e) {
            if (r.isForMainFrame()) tab.failed = true;
        }

        @Override
        public void onPageFinished(WebView v, String url) {
            String scheme = String.valueOf(Uri.parse(url).getScheme());
            if (!tab.failed && (scheme.equals("http") || scheme.equals("https"))) history.add(hi.show(url), v.getTitle());
            if (tab == current) showState();
        }

        @Override
        public void doUpdateVisitedHistory(WebView v, String url, boolean reload) {
            if (tab == current) showState();
            save();
        }
    }

    private class Chrome extends WebChromeClient {
        private final Tab tab;

        Chrome(Tab tab) { this.tab = tab; }

        @Override
        public void onProgressChanged(WebView v, int p) {
            if (tab != current) return;
            progress.setProgress(p);
            progress.setVisibility(p < 100 ? View.VISIBLE : View.INVISIBLE);
            ((Button) findViewById(R.id.reload)).setText(p < 100 ? "\u2715" : "\u21bb");
        }

        @Override
        public void onReceivedTitle(WebView v, String title) {
            if (v.getUrl() != null && title != null && !title.isEmpty()) history.retitle(hi.show(v.getUrl()), title);
        }

        /** target=_blank links and window.open, in a new tab; pop-ups nobody asked for are refused. */
        @Override
        public boolean onCreateWindow(WebView v, boolean dialog, boolean gesture, Message result) {
            if (!gesture) return false;
            Tab t = addTab(tab);
            t.parent = tab;
            select(t);
            ((WebView.WebViewTransport) result.obj).setWebView(t.web);
            result.sendToTarget();
            return true;
        }

        @Override
        public void onCloseWindow(WebView v) {
            close(tab);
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

    /** A hi:// link from another app: in a new tab, unless nothing has been opened yet. */
    @Override
    protected void onNewIntent(Intent i) {
        super.onNewIntent(i);
        String url = i.getDataString();
        if (url == null || hi == null || current == null) return;
        if (tabs.size() == 1 && web.getUrl() == null) open(url); else newTab(url, true);
    }

    @Override
    protected void onPause() {
        super.onPause();
        if (current != null) save();
    }

    @Override
    public void onBackPressed() {
        if (findBar.getVisibility() == View.VISIBLE) closeFind();
        else if (current != null && (web.canGoBack() || (current.parent != null && tabs.contains(current.parent)))) goBack();
        else super.onBackPressed();
    }
}
