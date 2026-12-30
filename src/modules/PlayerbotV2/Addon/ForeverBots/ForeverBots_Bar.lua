-- SPDX-License-Identifier: GPL-2.0-or-later
-- ForeverBots_Bar.lua: persistent 2-row Pet-Bar-style quick order bar.
-- Row 1: Action orders (Attack, Pull, Pull Back, Come, Fall Back) + 3-state Movement switch (Follow, Stay, Stop).
-- Row 2: 3-state Stance switch (Passive, Defensive, Aggressive) + Tank Lead toggle + Main window button.
-- Uses native WoW quickslot/highlight/border textures and SecureActionButtonTemplate so orders work in combat.

local _, ns = ...
local L = ns.L or setmetatable({}, { __index = function(_, k) return (k:gsub("^short:", "")) end })

local Bar = {}
ns.Bar = Bar

local BTN_SIZE = 30
local BTN_GAP  = 4
local GRP_GAP  = 8
local PAD_X    = 6
local PAD_Y    = 6
local ROW_GAP  = 5

local DEFAULT_DB = {
    shown        = true,
    autoHideSolo = false,
    locked       = false,
    scale        = 1.0,
    pos          = nil,
    moveState    = nil,
}

local frame
local moveBtns   = {}
local stanceBtns = {}
local leadBtn
local pendingVis = false

local function DB()
    ForeverBotsDB = ForeverBotsDB or {}
    local d = ForeverBotsDB.bar
    if type(d) ~= "table" then
        d = {}
        ForeverBotsDB.bar = d
    end
    for k, v in pairs(DEFAULT_DB) do
        if d[k] == nil then d[k] = v end
    end
    return d
end

local function IsGrouped()
    if IsInRaid and IsInRaid() then return true end
    if IsInGroup and IsInGroup() then return true end
    if GetNumPartyMembers and GetNumPartyMembers() > 0 then return true end
    return false
end

local function SavePos()
    if not frame then return end
    local point, _, relPoint, x, y = frame:GetPoint(1)
    if point and relPoint then
        DB().pos = { point, relPoint, math.floor((x or 0) + 0.5), math.floor((y or 0) + 0.5) }
    end
end

local function RestorePos()
    if not frame then return end
    frame:ClearAllPoints()
    local p = DB().pos
    if type(p) == "table" and p[1] and p[2] then
        frame:SetPoint(p[1], UIParent, p[2], p[3] or 0, p[4] or 0)
    else
        frame:SetPoint("BOTTOM", UIParent, "BOTTOM", 0, 140)
    end
end

-- Creates a PetActionButton-styled button using native WoW textures (no ActionButton_ShowOverlayGlow taint).
local function MakePetButton(parent, x, y, iconPath, title, desc, opts)
    opts = opts or {}
    local tmpl = opts.order and "SecureActionButtonTemplate" or nil
    local b = CreateFrame("Button", nil, parent, tmpl)
    b:SetSize(BTN_SIZE, BTN_SIZE)
    b:SetPoint("TOPLEFT", parent, "TOPLEFT", x, -y)

    local icon = b:CreateTexture(nil, "ARTWORK")
    icon:SetAllPoints()
    icon:SetTexture(iconPath)
    if not opts.noCrop then
        icon:SetTexCoord(0.08, 0.92, 0.08, 0.92)
    end
    b.fbIcon = icon

    -- Classic Pet Bar quickslot border
    local normal = b:CreateTexture(nil, "OVERLAY")
    normal:SetTexture("Interface\\Buttons\\UI-Quickslot2")
    normal:SetSize(BTN_SIZE * 1.73, BTN_SIZE * 1.73)
    normal:SetPoint("CENTER", b, "CENTER", 0, -1)
    b:SetNormalTexture(normal)

    -- Pressed & hover feedback
    b:SetPushedTexture("Interface\\Buttons\\UI-Quickslot-Depress")
    local hl = b:CreateTexture(nil, "HIGHLIGHT")
    hl:SetTexture("Interface\\Buttons\\ButtonHilight-Square")
    hl:SetBlendMode("ADD")
    hl:SetAllPoints()

    -- Active state glow (inner highlight + tinted outer border)
    local glowInner = b:CreateTexture(nil, "OVERLAY")
    glowInner:SetTexture("Interface\\Buttons\\CheckButtonHilight")
    glowInner:SetBlendMode("ADD")
    glowInner:SetAllPoints()
    glowInner:Hide()

    local glowOuter = b:CreateTexture(nil, "OVERLAY")
    glowOuter:SetTexture("Interface\\Buttons\\UI-ActionButton-Border")
    glowOuter:SetBlendMode("ADD")
    glowOuter:SetSize(BTN_SIZE * 1.75, BTN_SIZE * 1.75)
    glowOuter:SetPoint("CENTER", b, "CENTER", 0, 0)
    glowOuter:Hide()

    function b:SetActiveGlow(on, r, g, bl)
        if on then
            glowOuter:SetVertexColor(r or 1, g or 0.85, bl or 0.2, 0.95)
            glowInner:SetVertexColor(r or 1, g or 0.85, bl or 0.2, 0.6)
            glowOuter:Show()
            glowInner:Show()
        else
            glowOuter:Hide()
            glowInner:Hide()
        end
    end

    if opts.order and ns.RegisterSecureOrder then
        ns.RegisterSecureOrder(b, opts.order)
    end

    b:SetScript("OnEnter", function(self)
        if not GameTooltip then return end
        GameTooltip:SetOwner(self, "ANCHOR_TOP")
        GameTooltip:SetText(title)
        if desc and desc ~= "" then
            GameTooltip:AddLine(desc, 1, 1, 1, true)
        end
        GameTooltip:Show()
    end)
    b:SetScript("OnLeave", function()
        if GameTooltip then GameTooltip:Hide() end
    end)

    return b
end

function Bar.RefreshMove()
    local cur = DB().moveState
    for key, btn in pairs(moveBtns) do
        btn:SetActiveGlow(key == cur, 1.0, 0.85, 0.2)
    end
end

function Bar.SetMoveState(key)
    DB().moveState = key
    Bar.RefreshMove()
end

function Bar.RefreshStance()
    local cur = ns.StanceKey and ns.StanceKey() or "defensive"
    local colors = {
        nofight    = { 0.2, 1.0, 0.3 },
        defensive  = { 0.3, 0.7, 1.0 },
        aggressive = { 1.0, 0.25, 0.2 },
    }
    for key, btn in pairs(stanceBtns) do
        local c = colors[key] or colors.defensive
        btn:SetActiveGlow(key == cur, c[1], c[2], c[3])
    end
end

function Bar.RefreshLead()
    if not leadBtn then return end
    local state = ns.GetLeadState and ns.GetLeadState() or "off"
    if state == "on" then
        leadBtn:SetActiveGlow(true, 0.2, 1.0, 0.3)
    elseif state == "paused" then
        leadBtn:SetActiveGlow(true, 0.3, 0.7, 1.0)
    else
        leadBtn:SetActiveGlow(false)
    end
end

function Bar.UpdateVisibility()
    if not frame then return end
    local d = DB()
    local want = d.shown and (not d.autoHideSolo or IsGrouped())
    if InCombatLockdown and InCombatLockdown() then
        pendingVis = true
        return
    end
    pendingVis = false
    if want then
        frame:Show()
    else
        frame:Hide()
    end
end

function Bar.Build()
    if frame then return frame end
    local d = DB()

    local f = CreateFrame("Frame", "ForeverBotsOrderBar", UIParent, BackdropTemplateMixin and "BackdropTemplate" or nil)
    frame = f
    f:SetFrameStrata("MEDIUM")
    f:SetClampedToScreen(true)
    f:SetMovable(true)
    f:EnableMouse(true)
    f:RegisterForDrag("LeftButton")
    f:SetScript("OnDragStart", function(self)
        if not DB().locked or (IsShiftKeyDown and IsShiftKeyDown()) then
            self:StartMoving()
        end
    end)
    f:SetScript("OnDragStop", function(self)
        self:StopMovingOrSizing()
        SavePos()
    end)

    if f.SetBackdrop then
        f:SetBackdrop({
            bgFile   = "Interface\\Tooltips\\UI-Tooltip-Background",
            edgeFile = "Interface\\Tooltips\\UI-Tooltip-Border",
            tile     = true, tileSize = 16, edgeSize = 12,
            insets   = { left = 3, right = 3, top = 3, bottom = 3 },
        })
        f:SetBackdropColor(0.05, 0.05, 0.08, 0.88)
        f:SetBackdropBorderColor(0.55, 0.47, 0.25, 0.9)
    end

    -- Row 1: Attack, Pull, Pull Back, Come, Fall Back  |  Follow, Stay, Stop (3-state)
    local y1 = PAD_Y
    local x  = PAD_X

    local actions = {
        { order = "attack",    icon = "Interface\\Icons\\Ability_GhoulFrenzy",      title = L["Attack"],         desc = L["Bots attack your target."] },
        { order = "pull",      icon = "Interface\\Icons\\Ability_Hunter_SniperShot", title = L["Pull"],           desc = L["Your tank bots open on your target; the rest join once it is engaged."] },
        { order = "pull back", icon = "Interface\\Icons\\Ability_Rogue_Sprint",      title = L["Pull back"],      desc = L["The main tank bot opens on your target from range, runs back to the rally point (or where it stood) and tanks it there, so nothing else aggros."] },
        { order = "come",      icon = "Interface\\Icons\\Spell_Arcane_Blink",        title = L["Come"],           desc = L["Bots teleport to you."], pauseLead = true },
        { order = "fallback",  icon = "Interface\\Icons\\Ability_Rogue_Feint",       title = L["Fall back"],      desc = L["Every bot drops the fight and runs to the rally point, then re-forms there. It fights only what follows until you say Attack, Pull or Resume."] },
    }
    for _, a in ipairs(actions) do
        local b = MakePetButton(f, x, y1, a.icon, a.title, a.desc, { order = a.order })
        if a.pauseLead and ns.LeadPausedByOrder then
            b:HookScript("PostClick", function() ns.LeadPausedByOrder() end)
        end
        x = x + BTN_SIZE + BTN_GAP
    end

    x = x - BTN_GAP + GRP_GAP

    local moves = {
        { key = "follow",    order = "follow",    icon = "Interface\\Icons\\Ability_Tracking",       title = L["Follow"], desc = L["Bots follow you and only defend. They do not advance or pull until you say Attack, Pull or Resume."], pauseLead = true },
        { key = "stay",      order = "stay",      icon = "Interface\\Icons\\Spell_Nature_TimeStop",  title = L["Stay"],   desc = L["Bots hold where they stand."], pauseLead = true },
        { key = "disengage", order = "disengage", icon = "Interface\\Icons\\Spell_Shadow_Teleport",  title = L["Stop"],   desc = L["Bots stop attacking and go back to normal."] },
    }
    for _, m in ipairs(moves) do
        local b = MakePetButton(f, x, y1, m.icon, m.title, m.desc, { order = m.order })
        b:HookScript("PostClick", function()
            Bar.SetMoveState(m.key)
            if m.pauseLead and ns.LeadPausedByOrder then ns.LeadPausedByOrder() end
        end)
        moveBtns[m.key] = b
        x = x + BTN_SIZE + BTN_GAP
    end
    local row1Width = x - BTN_GAP + PAD_X

    -- Row 2: Stance 3-state (Passive, Defensive, Aggressive)  |  Tank Lead Toggle  |  Main Window button
    local y2 = y1 + BTN_SIZE + ROW_GAP
    local x2 = PAD_X

    local stances = {
        { key = "nofight",    icon = "Interface\\Icons\\Ability_Seal",             title = L["Passive"],    desc = L["Bots attack nothing at all; heals and buffs go on."] },
        { key = "defensive",  icon = "Interface\\Icons\\Ability_Defend",           title = L["Defensive"],  desc = L["Bots start nothing and fight only what you pull or what attacks the group."] },
        { key = "aggressive", icon = "Interface\\Icons\\Ability_Racial_BloodRage", title = L["Aggressive"], desc = L["Bots also attack anything hostile within about 10 yards of you."] },
    }
    for _, s in ipairs(stances) do
        local b = MakePetButton(f, x2, y2, s.icon, s.title, s.desc)
        b:SetScript("OnClick", function()
            if ns.SetStance then ns.SetStance(nil, s.key) end
            Bar.RefreshStance()
        end)
        stanceBtns[s.key] = b
        x2 = x2 + BTN_SIZE + BTN_GAP
    end

    x2 = x2 - BTN_GAP + GRP_GAP

    leadBtn = MakePetButton(
        f, x2, y2,
        "Interface\\Icons\\Ability_Warrior_DefensiveStance",
        L["Tank leads"],
        L["Left-click: on/off. Right-click: pause/resume. Green: on. Blue: paused."]
    )
    leadBtn:RegisterForClicks("LeftButtonUp", "RightButtonUp")
    leadBtn:SetScript("OnClick", function(_, button)
        if ns.LeadClick then ns.LeadClick(button) end
        Bar.RefreshLead()
    end)

    -- Right-aligned main window toggle button
    local menuBtn = MakePetButton(
        f, row1Width - PAD_X - BTN_SIZE, y2,
        "Interface\\AddOns\\ForeverBots\\Textures\\mono_fb64.tga",
        "WoW Forever Bots",
        L["Click to open or close the main window."],
        { noCrop = true }
    )
    menuBtn:SetScript("OnClick", function()
        if ns.ToggleMainWindow then ns.ToggleMainWindow() end
    end)

    local totalH = y2 + BTN_SIZE + PAD_Y
    f:SetSize(row1Width, totalH)
    f:SetScale(math.max(0.7, math.min(1.5, tonumber(d.scale) or 1.0)))
    RestorePos()

    Bar.RefreshMove()
    Bar.RefreshStance()
    Bar.RefreshLead()
    Bar.UpdateVisibility()
    return f
end

function Bar.Toggle()
    local d = DB()
    d.shown = not d.shown
    if not frame then Bar.Build() end
    Bar.UpdateVisibility()
    if ns.Print then
        ns.Print((d.shown and L["Order bar shown"] or L["Order bar hidden"]) .. "  (/fb bar)")
    end
end

function Bar.ToggleAutoHide()
    local d = DB()
    d.autoHideSolo = not d.autoHideSolo
    if not frame then Bar.Build() end
    Bar.UpdateVisibility()
    if ns.Print then
        ns.Print(d.autoHideSolo and L["Order bar: group only"] or L["Order bar: always visible"])
    end
end

function Bar.SetLocked(locked)
    DB().locked = locked and true or false
    if ns.Print then
        ns.Print(DB().locked and L["Order bar locked (Shift+drag to move)."] or L["Order bar unlocked."])
    end
end

function Bar.SetScale(n)
    n = tonumber(n)
    if not n then return end
    n = math.max(0.7, math.min(1.5, n))
    DB().scale = n
    if not frame then Bar.Build() end
    frame:SetScale(n)
    if ns.Print then
        ns.Print(string.format(L["Order bar scale: %.2f"], n))
    end
end

function Bar.Reset()
    local d = DB()
    d.pos = nil
    d.scale = 1.0
    d.shown = true
    if not frame then Bar.Build() end
    frame:SetScale(1.0)
    RestorePos()
    Bar.UpdateVisibility()
    if ns.Print then
        ns.Print(L["Order bar reset."])
    end
end

function Bar.LabelShown()
    return DB().shown and L["Hide order bar"] or L["Show order bar"]
end

function Bar.LabelVisibility()
    return DB().autoHideSolo and L["Order bar: group only"] or L["Order bar: always visible"]
end

local ev = CreateFrame("Frame")
for _, name in ipairs({ "PLAYER_ENTERING_WORLD", "GROUP_ROSTER_UPDATE", "PARTY_MEMBERS_CHANGED", "RAID_ROSTER_UPDATE", "PLAYER_REGEN_ENABLED" }) do
    pcall(ev.RegisterEvent, ev, name)
end
ev:SetScript("OnEvent", function(_, event)
    if event == "PLAYER_ENTERING_WORLD" then
        if not frame then Bar.Build() end
        Bar.RefreshStance()
        Bar.RefreshLead()
        Bar.UpdateVisibility()
    elseif event == "PLAYER_REGEN_ENABLED" then
        if pendingVis then Bar.UpdateVisibility() end
    else
        Bar.UpdateVisibility()
    end
end)
