package network.hi.browser;

import static org.junit.Assert.assertEquals;

import android.app.Instrumentation;
import android.content.Intent;

import androidx.test.ext.junit.runners.AndroidJUnit4;
import androidx.test.platform.app.InstrumentationRegistry;

import org.junit.Test;
import org.junit.runner.RunWith;

/** Opens the real hi network. */
@RunWith(AndroidJUnit4.class)
public class LiveTest {
    private final Instrumentation ins = InstrumentationRegistry.getInstrumentation();
    private MainActivity a;

    private String run(String js) throws Exception {
        String[] out = {null};
        ins.runOnMainSync(() -> a.web.evaluateJavascript(js, v -> { synchronized (out) { out[0] = v; } }));
        for (int i = 0; i < 50; i++) {
            synchronized (out) { if (out[0] != null) return out[0]; }
            Thread.sleep(100);
        }
        return "no answer";
    }

    private void expect(String js, String want) throws Exception {
        String got = "";
        for (int i = 0; i < 60; i++) {
            got = run(js);
            if (got.contains(want)) return;
            Thread.sleep(500);
        }
        assertEquals(js, want, got);
    }

    @Test
    public void opensHiSites() throws Exception {
        a = (MainActivity) ins.startActivitySync(new Intent(ins.getTargetContext(), MainActivity.class)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        expect("document.title", "search.hi");
        // A hi:// link, followed the way a person would.
        run("[...document.links].find(l => l.href.startsWith('hi://whois.hi')).click()");
        expect("document.title", "whois.hi");
        ins.runOnMainSync(() -> a.open("hi://accounts.hi/login"));
        expect("location.href", "http://accounts.hi/login");
        expect("document.forms.length > 0", "true");
        ins.runOnMainSync(() -> a.open("forum search words"));
        expect("location.pathname", "/search");
        // An ordinary site does not go through the relay, which would refuse it.
        ins.runOnMainSync(() -> a.open("example.com"));
        expect("document.title", "Example Domain");
        ins.runOnMainSync(() -> a.open("hi://search.hi/"));
        expect("document.title", "search.hi");
    }
}
