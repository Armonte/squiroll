//::manbow.CompileFile("data/system/network/dialog_address.nut", dialog.address);
//::manbow.CompileFile("data/system/network/dialog_port.nut", dialog.port);
//::manbow.CompileFile("data/system/network/dialog_connect.nut", dialog.connect);

item_table <- ::menu.common.LoadItemTextArrayUI("data/system/network/item.csv");
local fixArr = @(arr)[arr[0],arr[2],arr[1]]; 
item_table.lang0.upnp = fixArr(item_table.lang0.upnp);
item_table.lang1.upnp = fixArr(item_table.lang1.upnp);
item_table.lang0.allow_watch = fixArr(item_table.lang0.allow_watch);
item_table.lang1.allow_watch = fixArr(item_table.lang1.allow_watch);

// Japanese text: the game reads scripts as Shift-JIS, so it is written as escapes (the text is in the comment above, in brackets:
// a line must not end in a Japanese character).
local add = function(...) {
    for (local i = 0; i < vargv.len(); i = i+3) {
        local key = vargv[i];
        item_table.lang0[key] <- vargv[i+1];
        item_table.lang1[key] <- vargv[i+2];
    }
}
add(
    // (人数)
    "users",["\x90\x6c\x90\x94"],["Users"]
    // (IPアドレスを隠す / しない / する)
    ,"hide_ip",["\x49\x50\x83\x41\x83\x68\x83\x8c\x83\x58\x82\xf0\x89\x42\x82\xb7","\x82\xb5\x82\xc8\x82\xa2","\x82\xb7\x82\xe9"],["Hide IP address","Off","On"]
    // (観戦者にIPを公開 / しない / する)
    ,"share_ip",["\x8a\xcf\x90\xed\x8e\xd2\x82\xc9\x49\x50\x82\xf0\x8c\xf6\x8a\x4a","\x82\xb5\x82\xc8\x82\xa2","\x82\xb7\x82\xe9"],["Share IP with viewers","Off","On"]
    // (相手の名前を隠す / しない / する)
    ,"hide_name",["\x91\x8a\x8e\xe8\x82\xcc\x96\xbc\x91\x4f\x82\xf0\x89\x42\x82\xb7","\x82\xb5\x82\xc8\x82\xa2","\x82\xb7\x82\xe9"],["Hide opponent name","Off","On"]
    // (アイコンを隠す / しない / する)
    ,"hide_pfp",["\x83\x41\x83\x43\x83\x52\x83\x93\x82\xf0\x89\x42\x82\xb7","\x82\xb5\x82\xc8\x82\xa2","\x82\xb7\x82\xe9"],["Hide profile pictures","Off","On"]
    // (対戦を自動で承諾 / しない / する)
    ,"auto_accept",["\x91\xce\x90\xed\x82\xf0\x8e\xa9\x93\xae\x82\xc5\x8f\xb3\x91\xf8","\x82\xb5\x82\xc8\x82\xa2","\x82\xb7\x82\xe9"],["Accept matches at once","Off","On"]

    // (入力遅延)
    ,"input_delay",["\x93\xfc\x97\xcd\x92\x78\x89\x84","0","1","2","3","4","5","6","7","8","9"],["Input delay","0","1","2","3","4","5","6","7","8","9"]

    // what ::netplay is doing, and why it stopped
    // (ロビーに接続中...)
    ,"lobby_connecting",["\x83\x8d\x83\x72\x81\x5b\x82\xc9\x90\xda\x91\xb1\x92\x86\x2e\x2e\x2e"],["Connecting to the lobby..."]
    // (ロビーに接続できません)
    ,"lobby_failed",["\x83\x8d\x83\x72\x81\x5b\x82\xc9\x90\xda\x91\xb1\x82\xc5\x82\xab\x82\xdc\x82\xb9\x82\xf1"],["Could not reach the lobby server."]
    // (対戦相手を待っています...)
    ,"wait_match",["\x91\xce\x90\xed\x91\x8a\x8e\xe8\x82\xf0\x91\xd2\x82\xc1\x82\xc4\x82\xa2\x82\xdc\x82\xb7\x2e\x2e\x2e"],["Waiting for an opponent..."]
    // (対戦相手を探しています...)
    ,"find_match",["\x91\xce\x90\xed\x91\x8a\x8e\xe8\x82\xf0\x92\x54\x82\xb5\x82\xc4\x82\xa2\x82\xdc\x82\xb7\x2e\x2e\x2e"],["Looking for an opponent..."]
    // (接続中...)
    ,"joining",["\x90\xda\x91\xb1\x92\x86\x2e\x2e\x2e"],["Connecting..."]
    // (%s から対戦の申し込み (%d ms)\n承諾しますか？ (%d))
    ,"prompt",["\x25\x73\x20\x82\xa9\x82\xe7\x91\xce\x90\xed\x82\xcc\x90\x5c\x82\xb5\x8d\x9e\x82\xdd\x20\x28\x25\x64\x20\x6d\x73\x29\x5c\x6e\x8f\xb3\x91\xf8\x82\xb5\x82\xdc\x82\xb7\x82\xa9\x81\x48\x20\x28\x25\x64\x29"],["%s wants to play  (%d ms)\\nAccept?  (%d)"]
    // (%s の返事を待っています (%d ms)\n(%d))
    ,"asked",["\x25\x73\x20\x82\xcc\x95\xd4\x8e\x96\x82\xf0\x91\xd2\x82\xc1\x82\xc4\x82\xa2\x82\xdc\x82\xb7\x20\x28\x25\x64\x20\x6d\x73\x29\x5c\x6e\x28\x25\x64\x29"],["Waiting for %s to accept  (%d ms)\\n(%d)"]
    // (対戦相手)
    ,"opponent",["\x91\xce\x90\xed\x91\x8a\x8e\xe8"],["Your opponent"]
    // (対戦を断られました)
    ,"declined",["\x91\xce\x90\xed\x82\xf0\x92\x66\x82\xe7\x82\xea\x82\xdc\x82\xb5\x82\xbd"],["The other player declined."]
    // (相手がいなくなりました)
    ,"left",["\x91\x8a\x8e\xe8\x82\xaa\x82\xa2\x82\xc8\x82\xad\x82\xc8\x82\xe8\x82\xdc\x82\xb5\x82\xbd"],["The other player left."]
    // (返事がありませんでした)
    ,"expired",["\x95\xd4\x8e\x96\x82\xaa\x82\xa0\x82\xe8\x82\xdc\x82\xb9\x82\xf1\x82\xc5\x82\xb5\x82\xbd"],["The request was not answered in time."]
    // (相手から応答がありません)
    ,"no_answer",["\x91\x8a\x8e\xe8\x82\xa9\x82\xe7\x89\x9e\x93\x9a\x82\xaa\x82\xa0\x82\xe8\x82\xdc\x82\xb9\x82\xf1"],["No answer from the host."]
    // (相手にブロックされています)
    ,"blocked",["\x91\x8a\x8e\xe8\x82\xc9\x83\x75\x83\x8d\x83\x62\x83\x4e\x82\xb3\x82\xea\x82\xc4\x82\xa2\x82\xdc\x82\xb7"],["This player has blocked you."]
    // (ポート %d は使用中です)
    ,"port_used",["\x83\x7c\x81\x5b\x83\x67\x20\x25\x64\x20\x82\xcd\x8e\x67\x97\x70\x92\x86\x82\xc5\x82\xb7"],["Port %d is already in use."]
    // (1から65535の数字を入力してください)
    ,"bad_port",["\x31\x82\xa9\x82\xe7\x36\x35\x35\x33\x35\x82\xcc\x90\x94\x8e\x9a\x82\xf0\x93\xfc\x97\xcd\x82\xb5\x82\xc4\x82\xad\x82\xbe\x82\xb3\x82\xa2"],["Enter a number from 1 to 65535."]
    // (例: 192.0.2.1:10800)
    ,"bad_address",["\x97\xe1\x3a\x20\x31\x39\x32\x2e\x30\x2e\x32\x2e\x31\x3a\x31\x30\x38\x30\x30"],["Enter an address such as 192.0.2.1:10800"]
    // (接続を開始できません)
    ,"no_socket",["\x90\xda\x91\xb1\x82\xf0\x8a\x4a\x8e\x6e\x82\xc5\x82\xab\x82\xdc\x82\xb9\x82\xf1"],["Could not open a connection."]
);

// The game's own English labels do not say which entry hosts and which one joins.
foreach (key,text in {
    lobby_state = "Lobby"
    lobby_incomming = "Host in lobby"
    lobby_match = "Find a match"
    server = "Host by address"
    client = "Join by address"
    watch = "Watch by address"
    player_name = "Player name"
    port = "Port"
    allow_watch = "Allow viewers"
})item_table.lang1[key][0] = text;

local title = ::manbow.Texture();
title.Load("data/system/network/network_font.png");

local p = @(i,k)::UI.Config.SquirollPTR(::setting.network,i,"network",k);
local bol = @(i,sqi,k)::UI.Menu.Enum.Boolean(item_table,i,p(sqi,k));

local Ptr = @(i)::UI.Config.VanillaPTR(::config.network,i);
::UI.Menu.Create.call(this,
    ::UI.Menu.Page(
        ::UI.Menu.Struct.TitleSprite(title,800,416,64,224)
        ,::UI.Network.Buttons.Status(item_table,"lobby_state")
        //,::UI.Network.Buttons.Change(item_table,"lobby_select")
        ,::UI.Network.Buttons.Open(item_table,"lobby_incomming")
        ,::UI.Network.Buttons.Search(item_table,"lobby_match")
        ,::UI.Network.Buttons.Host(item_table,"server")
        ,::UI.Network.Buttons.Connect(item_table,"client")
        ,::UI.Network.Buttons.Watch(item_table,"watch")
        ,::UI.Menu.Value.String(item_table,"player_name",Ptr("player_name"),@()::menu.common.GetMessageText("input_name"))
        ,::UI.Network.Buttons.Port(item_table,"port",Ptr("hosting_port"),@()item_table.current().input_port[0])
        ,::UI.Menu.Enum.Boolean(item_table,"upnp",Ptr("upnp"))
        ,::UI.Menu.Enum.Boolean(item_table,"allow_watch",Ptr("allow_watch"))
    )
    ::UI.Menu.Page(
        ::UI.Menu.Struct.TitleSprite(title,800,416,64,224)
        ,::UI.Menu.Enum.Enum(item_table,"input_delay",p("input_delay","input_delay"))
        ,bol("hide_ip","hide_ip","hide_ip")
        ,bol("share_ip","share_watch_ip","share_watch_ip")
        ,bol("hide_name","hide_opponent_name","hide_name")
        ,bol("hide_pfp","hide_profile_pictures","hide_profile_pictures")
        ,bol("auto_accept","auto_accept","auto_accept")
    )
);

//mutex <- {
//    matchmaking = ::UI.Menu.Mutex(
//        page[0].item[2]
//        ,page[0].item[3]
//        ,page[0].item[4]
//        ,page[0].item[5]
//        ,page[0].item[6]
//        ,page[0].item[7]
//        ,page[0].item[8]
//        ,page[0].item[9]
//        //,page[0].item[10]
//        ,page[1].item[1]
//        ,page[1].item[2]
//        ,page[1].item[3]
//        ,page[1].item[4]
//        ,page[1].item[5]
//    )
//}

//local u = UpdateMain;
//function UpdateMain() {
//    if (::LOBBY.GetLobbyUserState() == ::LOBBY.NO_OPERATION)mutex.matchmaking.Unlock();
//    else mutex.matchmaking.Lock();
//    u();
//}

// While something is pending the menu only shows it: a button press belongs to
// the request on screen, not to the entry behind it. B gives up (netplay_update).
local help_prompt = ["B1","ok",null,"B2","cancel"];
local help_cancel = ["B2","cancel"];
local update_menu = UpdateMain;
function UpdateMain() {
    if (!::netplay.IsBusy())return update_menu.call(this);
    ::menu.help.Set(::netplay.phase == "prompt" ? help_prompt : help_cancel);
}

// One popup for as long as its text exists.
popups <- {
    status = false
    request = false
    function Update() {
        local s = ::netplay.StatusText() != null;
        if (s && !status)::UI.Popup.Utility.Notification.Top(::UI.Network.Dialog.Status);
        status = s;
        local r = ::netplay.RequestText() != null;
        if (r && !request)::UI.Popup.Utility.Dialog(::UI.Network.Dialog.Request);
        request = r;
    }
};
::loop.AddTask(popups);

// The menu closes for a match or because the player leaves it.
local terminate_menu = Terminate;
function Terminate() {
    ::netplay.Leave();
    terminate_menu.call(this);
}
local suspend_menu = Suspend;
function Suspend() {
    ::netplay.Leave();
    suspend_menu.call(this);
    ::menu.title.Hide();   // it stays open under this menu, and would be drawn over the match
}
local resume_menu = Resume;
function Resume() {
    if (is_suspend)::menu.title.Show();
    resume_menu.call(this);
}
