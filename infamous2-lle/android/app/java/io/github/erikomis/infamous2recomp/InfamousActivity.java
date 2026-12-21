package io.github.erikomis.infamous2recomp;

import android.os.Bundle;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.ViewGroup;
import android.view.WindowManager;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;

import org.libsdl.app.SDLActivity;

/**
 * SDL's activity running the recompiled EBOOT (libmain.so, entered through
 * SDL_main; infamous2_android.cpp sets up the folders and the environment).
 * inFAMOUS 2 is one executable, so there is no second activity and no spawn.
 * Input: a controller (DualSense or any SDL-known pad), or the on-screen
 * controls (TouchPad), which hide while a physical controller is connected.
 */
public class InfamousActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        // The NDK's shared C++ runtime first: libSDL2.so and the game need it.
        return new String[] { "c++_shared", "SDL2", "main" };
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        applySurfaceScale();
        if (!mBrokenLibraries && mLayout != null) {
            mLayout.addView(new TouchPad(this), new ViewGroup.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }
    }

    /**
     * ANDROID_SURFACE_SCALE (files/env.txt, 0.25..1): the size of the window
     * surface against the screen. The game renders at 1280x720 whatever the
     * screen, so a full-size surface (3504x2190 on the TB390FU) only makes the
     * GPU stretch every frame onto 7.7 million pixels; a smaller one is
     * stretched by the display hardware instead, for free. The on-screen
     * controls are their own view and stay at full resolution.
     */
    private void applySurfaceScale() {
        float scale = 1.0f;
        File env = new File(getFilesDir(), "env.txt");
        try (BufferedReader r = new BufferedReader(new FileReader(env))) {
            String line;
            while ((line = r.readLine()) != null) {
                line = line.trim();
                if (line.startsWith("ANDROID_SURFACE_SCALE="))
                    scale = Float.parseFloat(line.substring(22).trim());
                else if (line.equals("ANDROID_BENCH_NO_TOUCH=1"))
                    TouchPad.benchNoTouch = true;
            }
        } catch (Exception ignored) {
        }
        if (!(scale >= 0.25f && scale < 1.0f) || mSurface == null) return;
        DisplayMetrics m = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(m);
        int w = Math.round(m.widthPixels * scale) & ~1, h = Math.round(m.heightPixels * scale) & ~1;
        mSurface.getHolder().setFixedSize(w, h);
        Log.v("inFAMOUS2", "surface " + w + "x" + h + " (scale " + scale + " of "
                + m.widthPixels + "x" + m.heightPixels + ")");
    }
}
