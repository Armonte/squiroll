// Shows what ::netplay is doing for as long as there is something to show.
function Follow(max_width, line) {
    data = {line = line};
    obj.text <- ::UI.Text({
        max_length = max_width
        str = line()
        dx = @()(-width * sx / 2)
        dy = @()(-height * sy / 2 - 8)
    });
    Update = function() {
        local str = data.line();
        if (str == null) {
            Terminate();
            ::loop.DeleteTask(this);
            return;
        }
        if (str != obj.text.str)obj.text.Set(str);
    }
}

function Status() {
    ::UI.Network.Dialog.Follow.call(this, 380, @()::netplay.StatusText());
    if (!::config.network.upnp)return;
    local items = ::menu.network.item_table.current().upnp_state;
    obj.upnp <- ::UI.Text({
        str = items[0]
        sx = 0.66
        sy = 0.66
        y = 14
    });
    obj.upnp.x = -obj.upnp.width * 0.66 / 2;
    local update = Update;
    Update = function() {
        local state = ::UPnP.GetAsyncState();
        local good = state == 2 && ::UPnP.GetExternalIP() != "";
        local bad = state == 0 || (state == 2 && !good);
        local str = items[0] + " " + items[good ? 3 : bad ? 1 : 2];
        if (str != obj.upnp.str) {
            obj.upnp.Set(str);
            obj.upnp.sx = 0.66;
            obj.upnp.x = -obj.upnp.width * 0.66 / 2;
            obj.upnp.red = good ? 0.4 : 1;
            obj.upnp.green = bad ? 0.35 : 1;
            obj.upnp.blue = 0.4;
        }
        update.call(this);
    }
}

function Request() {
    ::UI.Network.Dialog.Follow.call(this, 500, @()::netplay.RequestText());
}
