package com.liquidlighting.app;

import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;

/** Quick-settings tile: one tap from the notification shade turns every light off. */
public class AllOffTile extends TileService {
    @Override
    public void onStartListening() {
        Tile t = getQsTile();
        if (t != null) { t.setLabel("Lights off"); t.setState(Tile.STATE_INACTIVE); t.updateTile(); }
    }

    @Override
    public void onClick() {
        NativeActions.allOff(getApplicationContext());
        Tile t = getQsTile();
        if (t != null) { t.setState(Tile.STATE_ACTIVE); t.updateTile(); }
    }
}
