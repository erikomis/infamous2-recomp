package io.github.erikomis.infamous2recomp;

import android.os.Bundle;
import android.view.ViewGroup;
import android.view.WindowManager;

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
        if (!mBrokenLibraries && mLayout != null) {
            mLayout.addView(new TouchPad(this), new ViewGroup.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }
    }
}
