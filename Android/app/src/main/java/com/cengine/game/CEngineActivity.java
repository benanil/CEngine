package com.cengine.game;

import org.libsdl.app.SDLActivity;

public class CEngineActivity extends SDLActivity {
    // the last library is the one SDL_main is looked up in
    @Override
    protected String[] getLibraries() {
        return new String[] { "SDL3", "CEngine" };
    }
}
