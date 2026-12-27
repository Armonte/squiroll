class Matchmaking extends ::UI.Menu.Entry {
    help = ["B1","ok",null,"B2","cancel",null,"LR","change"];
    room_title = [
        "Free","Novice","Veteran",//original lobbies
        "EU","NA","SA","Asia"//squiroll lobbies
    ];
    str_label = "";
    host = null;

    constructor (it, s) {
        base.constructor(it);
        str_label = s;
    }

    // Choose a room, then go.
    function OnClick() {
        if (lock)return;
        local val = elem.val;
        local hosting = host;
        ::menu.help.Set(help);
        target.Update = target.UpdateCommonItem;
        target.anime.highlight.Set(val.left,val.top,val.right,val.bottom);
        target.common_cursor = val.cursor;
        target.common_callback_ok = function() {
            val.Set(val.cursor.val);
            anime.highlight.Reset();
            ::network.local_device_id = ::input_all.GetLastDevice();
            ::netplay.BeginMatchmaking(val.cursor.val,hosting);
            val = null;
        };
        target.common_callback_cancel = function() {
            anime.highlight.Reset();
            val = null;
        }
    }

    function Initialize() {
        local lang = item_table.current();
        local opts = room_title;
        if (::debug.dev())opts.push("Dev");
        elem = {
            label = ::UI.Text({
                str = lang[str_label][0]
                x = ::UI.Menu.left
                y = ::UI.Menu.item_y + (idx * ::UI.Menu.spacing)
            })
            users = ::UI.Text({
                str = lang.users[0]
                x = ::UI.Menu.center
                left = 0
                dx = @()::math.fmax(::UI.Menu.center - ((width * sx) / 2), left)
                y = ::UI.Menu.item_y + (idx * ::UI.Menu.spacing)
            })
            val = ::UI.Enum({
                values = opts
                cursor = this.Cursor(1,opts.len(),::input_all)
                x = ::UI.Menu.right
                y = ::UI.Menu.item_y + (idx * ::UI.Menu.spacing)
                blue = 0
            })
        }
        // Never on top of the label, whatever the language.
        elem.users.left = elem.label.x + elem.label.width * elem.label.sx + 24;
        local w = 0;
        local h = 0;
        foreach (str in opts) {
            elem.val.Set(str);
            if (elem.val.width > w)w = elem.val.width;
            if (elem.val.height > h)h = elem.val.height;
        }
        elem.val.x -= (w * elem.val.sx);
        elem.val.left = elem.val.x - 8;
        elem.val.right = elem.val.x + w + 8;
        elem.val.top = elem.val.y + 10;
        elem.val.bottom = elem.val.top + h + 3;
        local room = room_title.find(::config.network.lobby_name);
        elem.val.cursor.val = room == null ? 0 : room;   // a saved room that is not listed
    }

    function Update() {
        local online = ::LOBBY.GetNetworkState() == 2;
        elem.users.Set(::format("%s: %s",
            item_table.current().users[0],
            online ? ::lobby.user_count()+"" : "-"
        ));
        base.Update();
    }
}


class Search extends Matchmaking {
    constructor (it, s) {
        base.constructor(it,s);
        host = false;
    }
}

class Open extends Matchmaking {
    constructor (it, s) {
        base.constructor(it,s);
        host = true;
    }
}

// The UDP port the lobby and "Host by address" listen on.
class Port extends ::UI.Menu.Value.String {
    function OnClick() {
        if (lock)return;
        local txt = elem.val;
        local p = ptr;
        ::Dialog(2, Message(), function(ret) {
            if (!ret)return;
            local port = 0;
            try port = strip(ret).tointeger()
            catch(e);
            if (port < 1 || port > 65535)return ::Dialog(0, ::netplay.Text("bad_port"));
            p.set(port);
            txt.Set(port + "");
        }, p.get() + "");
    }
}

// What a page is for, under the title.
class Subtitle extends ::UI.Menu.Struct.Label {
    selectable = false;
    function Initialize() {
        base.Initialize();
        elem.label.dx = @()(::UI.Menu.center - (width * sx) / 2);
        elem.label.Set(elem.label.str);
        elem.label.blue = 0.6;
    }
}

// Host with a code / enter one. The same code joins a waiting host and watches a
// match that has started.
class HostCode extends ::UI.Menu.Struct.Label {
    function OnClick() {
        if (lock)return;
        ::network.local_device_id = ::input_all.GetLastDevice();
        if (!::netplay.HostGame())::Dialog(0, ::format(::netplay.Text("port_used"), ::config.network.hosting_port));
    }
}

class JoinCode extends ::UI.Menu.Struct.Label {
    function OnClick() {
        if (lock)return;
        ::network.local_device_id = ::input_all.GetLastDevice();
        ::Dialog(2, ::netplay.Text("enter_code"), function(ret) {
            if (!ret)return;
            local code = ::UI.Network.Buttons.ParseCode(ret);
            if (!code)return ::Dialog(0, ::netplay.Text("bad_code"));
            ::netplay.JoinGame(code);
        }, ::UI.Network.Buttons.CopiedCode());
    }
}

// 3 to 8 characters without 0, O, 1 and I; spaces and dashes are for the reader.
function ParseCode(text) {
    local code = "";
    foreach (c in text.toupper()) {
        if (c == ' ' || c == '-')continue;
        if ("ABCDEFGHJKLMNPQRSTUVWXYZ23456789".find(c.tochar()) == null)return null;
        code += c.tochar();
    }
    return code.len() >= 3 && code.len() <= 8 ? code : null;
}

function CopiedCode() {
    local text = strip(::manbow.GetClipboardString() + "");
    return text.len() <= 8 && ParseCode(text) == text ? text : "";
}

class GamesList extends ::UI.Menu.Struct.Label {
    function OnClick() {
        if (lock)return;
        target.ShowPage(1);
    }
}

// First line of the games list.
class GamesStatus extends ::UI.Menu.Entry {
    count = -1;   // -1: no answer yet, -2: no server
    function Initialize() {
        elem = {label = ::UI.Text({
            dx = @()(::UI.Menu.center - (width * sx) / 2)
            y = ::UI.Menu.item_y + (idx * ::UI.Menu.spacing)
            blue = 0.6
        })};
    }
    function Update() {
        local str = count > 0 ? ::format(::netplay.Text("games_count"), count)
            : ::netplay.Text(count == 0 ? "games_none" : count == -1 ? "games_loading" : "room_server");
        if (str != elem.label.str)elem.label.Set(str);
        base.Update();
    }
}

// One game of the list: join it, or watch it when it has started.
class Game extends ::UI.Menu.Entry {
    selectable = false;
    game = null;

    function Initialize() {
        elem = {
            label = ::UI.Text({
                max_length = 380
                x = ::UI.Menu.left
                y = ::UI.Menu.item_y + (idx * ::UI.Menu.spacing)
            })
            val = ::UI.Text({
                dx = @()(::UI.Menu.right - (width * sx))
                y = ::UI.Menu.item_y + (idx * ::UI.Menu.spacing)
            })
        };
        SetGame(game);
    }

    function SetGame(g) {
        game = g;
        selectable = g != null;
        if (!elem)return;
        local name = g ? g.name : "";
        local state = g ? ::netplay.Text(g.playing ? "running_game" : "open_game") : "";
        if (name != elem.label.str)elem.label.Set(name);
        if (state != elem.val.str)elem.val.Set(state);
        elem.val.red = g && g.playing ? 1 : 0.4;
        elem.val.blue = g && g.playing ? 0.3 : 0.5;
        elem.val.green = g && g.playing && !g.viewers ? 0.35 : 1;
    }

    function OnClick() {
        if (!game)return;
        if (game.playing && !game.viewers)return ::Dialog(0, ::netplay.Text("no_viewers"));
        ::network.local_device_id = ::input_all.GetLastDevice();
        ::netplay.JoinGame(game.code);
    }
}

// Host / join / watch by address.
class Direct extends ::UI.Menu.Struct.Label {
    function OnClick() {
        if (lock)return;
        ::network.local_device_id = ::input_all.GetLastDevice();
        Start();
    }

    // Accepts "address" or "address:port".
    function AskAddress(watch) {
        local cfg = ::config.network;
        local text = cfg.target_host + ":" + cfg.target_port;
        local copied = ::network.GetIPAddress(::manbow.GetClipboardString() + "");
        if (copied != "")text = copied;
        ::Dialog(2, item_table.current().input_address[0], function(ret) {
            if (!ret)return;
            local target = ::UI.Network.Buttons.ParseAddress(ret);
            if (!target)return ::Dialog(0, ::netplay.Text("bad_address"));
            ::UI.Network.Buttons.Join(target.host, target.port, watch);
        }, text);
    }
}

class Host extends Direct {
    function Start() { ::UI.Network.Buttons.StartHost(); }
}

class Connect extends Direct {
    function Start() { AskAddress(false); }
}

class Watch extends Direct {
    function Start() { AskAddress(true); }
}

function ParseAddress(text) {
    text = strip(text);
    local port = 10800;
    local colon = text.find(":");
    if (colon != null) {
        try port = text.slice(colon + 1).tointeger()
        catch(e) return null;
        text = strip(text.slice(0, colon));
    }
    if (text == "" || port < 1 || port > 65535)return null;
    return {host = text, port = port};
}

function StartHost() {
    if (!::netplay.Host())::Dialog(0, ::format(::netplay.Text("port_used"), ::config.network.hosting_port));
}

function Join(host, port, watch) {
    if (!::netplay.ConnectDirect(host, port, watch))::Dialog(0, ::netplay.Text("no_socket"));
}

class Status extends ::UI.Menu.Struct.Label {
    selectable = false;
    colors = [[1,0.35,0.35],[1,0.9,0.3],[0.4,1,0.5]];   // offline, connecting, online

    function Initialize() {
        local lang = item_table.current()[str_label];
        elem = {
            label = ::UI.Text({
                str = lang[0]+": "
                x = ::UI.Menu.center
                dx = @()(::UI.Menu.center - (width * sx))
                y = ::UI.Menu.item_y + (idx * ::UI.Menu.spacing)
            })
            val = ::UI.Text({
                str = lang[1]
                x = ::UI.Menu.center
                y = ::UI.Menu.item_y + (idx * ::UI.Menu.spacing)
                green = 0
                blue = 0
            })
        }
    }

    function Update() {
        local state = ::LOBBY.GetNetworkState();
        if (state < 0 || state > 2)state = 0;
        local c = colors[state];
        foreach (i,k in ["red","green","blue"]) {
            elem.val[k] = c[i];
        } 
        elem.val.Set(item_table.current()[str_label][1+state]);
        base.Update();
    }
}
