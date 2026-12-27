// Japanese text: the game reads scripts as Shift-JIS, so it is written as escapes (the text is in the comment above, in brackets:
// a line must not end in a Japanese character).
local item_table = {
    lang0 = {
	// (判定の表示 / 無効 / 有効)
	hitbox = ["\x94\xbb\x92\xe8\x82\xcc\x95\x5c\x8e\xa6","\x96\xb3\x8c\xf8","\x97\x4c\x8c\xf8"]
	// Discord連携(次回起動から) / 無効 / 有効
	discord = ["\x44\x69\x73\x63\x6f\x72\x64\x98\x41\x8c\x67\x28\x8e\x9f\x89\xf1\x8b\x4e\x93\xae\x82\xa9\x82\xe7\x29","\x96\xb3\x8c\xf8","\x97\x4c\x8c\xf8"]
	// (ロールバック / 無効 / 有効)
	rollback = ["\x83\x8d\x81\x5b\x83\x8b\x83\x6f\x83\x62\x83\x4e","\x96\xb3\x8c\xf8","\x97\x4c\x8c\xf8"]
    }
    lang1 = {
        hitbox = ["View hitboxes","Disabled","Enabled"]
        discord = ["Use Discord (next start)","Disabled","Enabled"]
        rollback = ["Rollback netcode","Disabled","Enabled"]
    }
};

local ptr = {
	hitbox = ::UI.Config.SquirollPTR(::overlay,"enabled","hitbox_vis","enabled")
	discord = ::UI.Config.SquirollPTR(::discord,"enabled","misc","discord_integration")
	// [#45] Netcode preference: ON = GekkoNet rollback, OFF = vanilla delay.
	// Writes ::setting.network.gekko_enabled (read by the #44 handshake
	// negotiation) and persists to config [network] gekko_enabled. The actual
	// per-match netcode is the symmetric AND of both peers' preference (#44),
	// so a rollback-preferring player still gets delay vs a delay-only opponent.
	rollback = ::UI.Config.SquirollPTR(::setting.network,"gekko_enabled","network","gekko_enabled")
};

::UI.Menu.Create.call(this,
    ::UI.Menu.Page(
        ::UI.Menu.Struct.Title("Squiroll"),
        ::UI.Menu.Enum.Boolean(item_table,"hitbox",ptr.hitbox),
        ::UI.Menu.Enum.Boolean(item_table,"discord",ptr.discord),
        ::UI.Menu.Enum.Boolean(item_table,"rollback",ptr.rollback)
    )
);
