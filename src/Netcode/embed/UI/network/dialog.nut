function Matchmaking() {
    data = {
        item_table = ::menu.network.item_table.current()    
    };
    obj.text <- ::UI.Text({
        str = ""
        dx = @()(-width / 2)
        dy = @()(-height / 2 - 8)
    });
    Update = function() {
        if (::network.ready) { 
            Terminate();
            ::loop.DeleteTask(this);
            return;
        }
        local str = "";
        switch (::LOBBY.GetLobbyUserState()) {
            case 100:
            case 200:
            case 102:
            case 202:
                str += data.item_table.wait_incomming[0];
                break;
            default:
                str += "Standby...";
                break;
        }
        local req = ::network.request;
        if (req) {
            str = data.item_table.match_found[0];
            obj.text.Set(str);
            ::UI.Popup.Utility.Dialog(::UI.Network.Dialog.Prompt);
            return;
        }
        
        obj.text.Set(str);
    };

    if (::config.network.upnp) {
        obj.text.dy = null;
        obj.text.y = -40;
        obj.status <- ::UI.Text({
            str = ""
            ,sx = 0.66
            ,sy = 0.66
            ,y = 10
        });
        obj.status_str <- ::UI.Text({
            str = data.item_table.upnp_state[0]
            ,sx = 0.66
            ,sy = 0.66
            ,dx = @()(-width * sx - 8)
            ,y = 10
        });

        local update = Update;
        Update = function() {
            local upnp_state = ::UPnP.GetAsyncState();
            switch (upnp_state) {
                case 0:
                    obj.status.Set(data.item_table.upnp_state[1]);
                    obj.status.red = 1;
                    obj.status.green = 0;
                    obj.status.blue = 0;
                    break;
                case 1:
                    obj.status.Set(data.item_table.upnp_state[2]);
                    obj.status.red = 1;
                    obj.status.green = 1;
                    obj.status.blue = 0;
                    break;
                case 2:
                    if (::UPnP.GetExternalIP() == "") {
                        obj.status.Set(data.item_table.upnp_state[1]);
                        obj.status.red = 1;
                        obj.status.green = 0;
                        obj.status.blue = 0;
                    }else {
                        obj.status.Set(data.item_table.upnp_state[3]);
                        obj.status.red = 0;
                        obj.status.green = 1;
                        obj.status.blue = 1;
                    }
                    break;
                case 3:
                    obj.status.Set(data.item_table.upnp_state[2]);
                    obj.status.red = 1;
                    obj.status.green = 1;
                    obj.status.blue = 0;
                    break;
            }
            update();
        }
    }
}

function Prompt() {
    data = {
        item_table = ::menu.network.item_table.current()
    }
    obj.text <- ::UI.Text({
        str = ""
        dx = @()(-width / 2)
        dy = @()(-height / 2 - 8)
    });
    Update = function() {
        local timeleft = 30 - (::netplay.timeout / 60);
        local req = ::network.request;
        // The request is gone when the other player cancels or stops waiting.
        if (!timeleft || ::network.ready || !req) {
            Terminate();
            ::loop.DeleteTask(this);
            return;
        }
        local str = ::format("%s \\n%s#%dms(%d)"
            data.item_table.match_found[0]
            ,req.name
            ,::network.GetDelay()
            ,timeleft
        );
        obj.text.Set(str);
    }
}

// Status of a pending host / join / watch by address.
function Direct() {
    obj.text <- ::UI.Text({
        str = ""
        dx = @()(-width * sx / 2)
        dy = @()(-height / 2 - 8)
    });
    Update = function() {
        local items = ::menu.network.item_table.current();
        switch (::netplay.direct) {
            case "host":
                local str = items.wait_incomming[0] + " (" + ::config.network.hosting_port + ")";
                if (!::setting.network.hide_ip && ::punch.ip_available())str = items.wait_incomming[0] + " " + ::punch.get_ip();
                if (str != obj.text.str)obj.text.Set(str);
                return;
            case "join":
            case "watch":
                local str = items[::netplay.direct == "join" ? "connect" : "connect_watch"][0];
                if (str != obj.text.str)obj.text.Set(str);
                return;
        }
        Terminate();
        ::loop.DeleteTask(this);
        local error = ::netplay.direct_error;
        ::netplay.direct_error = null;
        if (error)::Dialog(0, error);
    };
}
