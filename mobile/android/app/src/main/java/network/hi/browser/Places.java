package network.hi.browser;

import android.content.Context;
import android.content.SharedPreferences;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;

/** A list of pages kept between launches, newest first, each address once. Addresses are as shown (hi://…). */
final class Places {
    static final class Place {
        final String url;
        String title;
        final long time;

        Place(String url, String title, long time) {
            this.url = url;
            this.title = title;
            this.time = time;
        }
    }

    private final SharedPreferences prefs;
    private final String key;
    private final int limit;
    final List<Place> all = new ArrayList<>();

    Places(Context c, String key, int limit) {
        prefs = c.getSharedPreferences("places", Context.MODE_PRIVATE);
        this.key = key;
        this.limit = limit;
        try {
            JSONArray a = new JSONArray(prefs.getString(key, "[]"));
            for (int i = 0; i < a.length(); i++) {
                JSONObject o = a.getJSONObject(i);
                all.add(new Place(o.getString("url"), o.optString("title"), o.optLong("time")));
            }
        } catch (JSONException e) {
            all.clear();
        }
    }

    boolean contains(String url) {
        for (Place p : all) if (p.url.equals(url)) return true;
        return false;
    }

    void add(String url, String title) {
        all.removeIf(p -> p.url.equals(url));
        all.add(0, new Place(url, title == null ? "" : title, System.currentTimeMillis()));
        while (all.size() > limit) all.remove(all.size() - 1);
        save();
    }

    /** Pages often set their title after they have loaded. */
    void retitle(String url, String title) {
        for (Place p : all)
            if (p.url.equals(url)) {
                if (!p.title.equals(title)) {
                    p.title = title;
                    save();
                }
                return;
            }
    }

    void remove(String url) {
        all.removeIf(p -> p.url.equals(url));
        save();
    }

    void clear() {
        all.clear();
        save();
    }

    private void save() {
        JSONArray a = new JSONArray();
        try {
            for (Place p : all) a.put(new JSONObject().put("url", p.url).put("title", p.title).put("time", p.time));
        } catch (JSONException e) {
            return;
        }
        prefs.edit().putString(key, a.toString()).apply();
    }
}
