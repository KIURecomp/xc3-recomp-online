# Multiplayer

Up to seven players can share a party in *Xenoblade Chronicles 3* 3.0.0. Each player uses their own save and camera.
Party members must have the same add-on packs and be playing the same campaign.

## Connect

Open **F1 → Online**, enter your name and either host a relay or join one by address. To run a standalone relay,
start `xc3.exe --relay`. On a LAN, other players connect to the host's LAN address. For internet play, forward TCP
and UDP on the relay port or use a VPN. A TCP-only connection also works.

The same settings are available under `[multiplayer]` in `xc3.ini`.

| Key | Default | Meaning |
|---|---|---|
| `mp_name` | empty | Unique player name, up to 23 UTF-8 bytes |
| `mp_server` | empty | Relay hostname, `host:port` or `[ipv6]:port` |
| `mp_host` | `0` | Set to `1` to run the relay inside this game |
| `mp_port` | `24873` | Relay port for TCP and UDP |
| `mp_password` | empty | Optional relay password, up to 23 UTF-8 bytes, sent in plain text |
| `mp_wipe` | `own` | Respawn at your landmark. With `leader`, follow the leader after 20 seconds if you have visited their map. |

### Two players on one machine

Give each instance a different name and `--profile <folder>`. Host on the first and join `127.0.0.1` on the second.
Set `pad_number = 1` and `pad_number = 2` respectively to keep each controller assigned while its window is unfocused.

## Parties and saves

The leader invites players from **Online**. Joining distributes the available characters, keeping controlled
characters and Ouroboros pairs together where possible. Characters held by a player in combat can be reassigned
after the battle. Outside combat, offer a character trade or gift from **Online**. The holder must accept.
Leaving returns your roster to you. Disconnecting releases your characters to the remaining members.

Each campaign has six directly playable characters. In the base game the holder of the seventh slot chooses the
AI-controlled Hero. If all your characters are unavailable, you spectate and can change whom you watch from **Online**.
The other members' games lock the Heroes screen, so only that holder puts another Hero in the party. To the game's
check of whether a Hero is available, the lock spares the party's own Hero (`mp_hero_lock_holds` in
`runtime/mp_party.c`): a discussion at a rest spot that needs a Hero is held with the party's Hero on every game whose
save has unlocked it, as in the single-player game, and needing another Hero it says "The specified Hero is not
available for this discussion." In run cont416 the lock made the party's Teach, Dee's, unavailable on Ann's game, and
Colony Gamma's "Request from Teach" (quest 253) could not be held there.

Each character stays claimed by the player who received it when they joined, or through a trade or gift. When the
story removes and later returns characters, each one goes back to its claimant, even if another player is controlling
it. This happens after a battle if the current holder is fighting. A character that is new to the party is claimed by
the player who claims its Ouroboros partner, or else by the player with the fewest claims. The result does not depend
on which game reports the character first. Players with no claimed characters present spectate.

Every character in a member's game has one holder, whose game runs its AI. If the claimant's game does not have the
character, another member holds it temporarily. A trade request for a character that no game has claims it. The
automated tests use these requests, but **Online** lists only characters that are present.

The story changes the party on each game a few seconds apart, and a game reports its party only between scenes. While
a member's game is changing its party, what it lacks counts as a report still to come. A game is changing its party
while it plays a story scene (for up to 20 seconds of one scene) or loads a map, and for 3 seconds after that and after
its party or story point changes. During that time its player keeps the characters they hold, and a character the
story brings goes straight to its claimant. When the game has settled, a character it still lacks goes to a member
whose game has it and has settled. While every game that has the character is still changing its party, the holder
keeps it. A character therefore does not pass through other players' hands during a story change, and its control
and fade change once.

The relay logs every change of holder or claim in the host's log, once, as
`mp: party of <leader>: <character> goes from <member> to <member>: <reason> (<event>)`. A holder who keeps a character
their game has just left out is logged once as `<character> stays with <member>: ... held through the change`.

## Who you see

Every game has the whole party. A character that another member plays is shown where that member has it while they
are on your map and within 140 metres (150 metres once shown, so a member at the limit does not flicker): in the
field, in a battle only one of you has entered, and standing still through their pause or lesson card. Your game's AI
plays your copy of the character with your party only when the member is farther away, on another map, offline, or
in a story scene of their own for more than 30 seconds. The base game's Hero always stays with each game's own AI.
A member who is farther away but on your map still decides the character's health: your copy has the HP and
maximum HP the character has on their game, and it is down while it is down there. A character down on its
holder's game is never your AI's fighter at full HP, and only its holder's game, or a member near it, can revive it.
The log says when this starts and when the character falls or stands:
`mp: Noah's member Ann is 156 m away, out of range: this game's AI moves the character, with 0 of 886 HP as on Ann's game`.

The change between the two never moves a character across the map. When the member comes near, your AI's character
stands still and fades out, and the member's fades in where they really are. When the member goes, the character
fades out where they were last seen and fades in behind you. Each fade takes a quarter of a second. Side by side
(within 6 metres on the way in, 20 metres on the way out) there is no fade: the character glides over, or your AI
walks it back.

A member with no playable character watches another member's character and moves nobody. A player outside your party
is one translucent figure of the character they control: it is in no party slot, battle or HUD of your game, has no
collision and cannot be targeted. It only shows their place and motion: no hit, heal, buff or healing field ever comes
from it or reaches it, and should the game ever try one, it is dropped and the log says so once per player and kind
(`mp: <player>'s figure would give a heal here: dropped`). A player who only watches is not shown outside their party.
Membership follows the party roster, held for 5 seconds when the roster lacks a member for a moment (a map load, the
game's start), so a member is never drawn as an outsider.

A member's character is opaque on every other member's game except during its own quarter-second fade. Opacity is set
through the game, which hands it to the character's model only when told of a change; written straight into memory, a
fade was drawn only when one of the game's own happened to run, and could stay half-way. Each frame checks every
character another member holds: an opacity of ours left below 1 is put back, and a model or a game channel that keeps
it part-faded for 2 seconds is put right. At most every 10 seconds a character's line says who and why, for example
`mp: Eunie (slot 2, Bea's) is drawn at 0.45 opacity here: its model kept an opacity the game was not told had changed`.

Each frame names one mover for every body. Should two ever claim one, the game refuses the second and writes
`mp: character slot N driven by A and B` to the log, once a slot.

Characters use their holder's level, class, Arts, skills, gems, accessories and outfit. Each game restores its own
records for progression and saving. Your copy of a borrowed character earns local rewards. Story changes and Hero
unlocks follow your save. Only the holder changes a character's build: what you change in the menus on a character
another member holds is dropped when the menu closes, and the holder's build is shown again. That is the whole record:
the class in use with the Arts, skills and gems of each class, the accessories and the outfit, also when a menu lesson
(such as the class lesson, 23) ends the menu. The log names what went, once per menu and character:
`mp: Eunie (Bea's): what this game changed in a menu or a scene is dropped (the class (5 here, 3 in Bea's build) with
its Arts): Bea's build is shown again`. For the outfit it names the byte of the record's look that differed, as
`the outfit (byte +0x30f4: 7 here, 2 in Bea's build)`.

A character's dirt is no part of its build. The game keeps it in the record next to the outfit (a byte from 0 to
100 at +0x30fc) and every game changes it for its own copy of each party character as the party swims, crosses some
grounds or stands in the rain. Before, the holder's game sent a new build at each change and the other games rebuilt
the character's model with a fade for it, and each game's own change was taken for a menu edit: in run cont41 Ann's
game logged `dropped (the outfit)` 59 times in 40 minutes, after nearly each of her 69 camp visits. Each game now
keeps its own dirt for every character, sends none and saves its own.

Money and the inventory belong to each save. Pickups in the field are given to every member (see below); what you
buy, sell or craft is yours alone. A purchase a quest asks for is made by each member in their own game, with their
own money.

## Encounters and story

- Party members within 35 metres join a battle. The encounter owner runs the enemies, applies damage and reactions,
  and reports defeats. Each player controls their characters' attacks. Players outside the party can watch
  translucent enemies. They watch from more than 35 metres away: nearer, the enemy is their own game's, with its own
  AI, so that a solo player and a party can each fight their own copy of a story enemy at the same spot (in runs
  cont53 and cont54 the party's Consul K followed the solo player's fight and the party's story battle could not
  begin). Retrying a Named Grave respawns it for party members on the same map.
- Every enemy of a member's battle joins the battle of each member within 35 metres of it, also one that links in,
  is called in or aggroes after the battle began, and also when the member's game follows another game for it. One
  game runs each enemy: the game that had it in battle first, and a later one follows it. A game whose member plays a
  character takes an enemy over from the game of a member who only watches as soon as it has the enemy in battle,
  as the others do not take their battles from a watcher's game. In run cont39 two enemies that joined Ann's battle
  late were run by Dee's game, which only watched, and never reached Bea's and Cal's battles. The log says
  `mp: enemy 612/0 of Ann's battle (their game runs it), 12 m from this player: it joins this game's battle` and
  `mp: enemy 612/0: Dee's game ran it, and Dee only watches; this game's member plays, so this game runs it ...`.
- A game makes its own copy of a member's enemy that it lacks only from the list of the game that runs the enemy. A
  game that follows another for an enemy can still list it after the defeat: in run cont67 Bea's game was held in a
  Chain Attack when Ann defeated enemy 988, and the other games made eleven copies of it from Bea's list. A defeat
  that comes during this game's Chain Attack is applied after it, however long the Chain Attack lasts.
- An enemy has one HP for the party: the encounter owner's. The other members' games report the damage their
  characters dealt, the owner takes it off, and no other game defeats the enemy before the owner does. Each game
  still gives its own copy of an enemy its level and maximum HP.
- The owner's defeat ends the enemy on every game, even one where the game's own HP floor holds it at 1. The game
  gives that floor to an enemy that its own party is not fighting. On a watcher's game every character stands on its
  holder's game, so in run cont75 enemies 1254, 1255 and 1258 of quest 89 stayed there at 1 HP after Ann's game had
  defeated them. That game then ran them itself, and nothing could end the fight until its view left them 100 metres
  behind. Enemies that fight each other ("Who will you assist?") hold each other at a floor above 1 until a party
  joins, and that floor is lowered the same way on a game whose party is not fighting them: in run cont100 the watcher
  Dee's game kept enemies 1115 and 1117 of Dies Arch alive at 2049 HP after Ann's game had defeated them. A floor above
  1 on an enemy in this game's own battle belongs to a script, such as a story enemy held at a threshold until its
  scene: the defeat waits until the script lifts it.
- Games name an enemy by its type, its spawn point and its number among the enemies of that type at that spawn
  point. An enemy keeps its number while it lives, so when the first of a story battle's pair falls, the second keeps
  its number on every game. Before, the game that removed the first enemy renumbered the second, and its defeat
  named an enemy the other games had already beaten. They then made a copy of the second and fought it on for
  another 20 seconds.
- A character's HP and maximum HP are those of the game of the player who holds it. The other games show them
  every frame, including a level gained during the battle, and a hit an enemy lands on their copy takes nothing
  off: the character loses HP and falls only when it does on its holder's game. Heals and revives by other members
  are sent to the holder, who applies them.
- A member whose characters are all down stays in the battle while another member's character stands there, and
  stays with their own fallen character: they do not switch to watching someone else. A
  healer's player revives them as in the single-player game, and they get up when the party wins. The battle is lost
  when the last member's character falls: every member returns to their landmark. A lost story battle does not offer
  the Game Over menu's Retry in a party: the battle starts again when the party walks back to it.
  A character that fell in a battle stays down in it on the other games while the battle lasts, even when its holder's
  game, now out of range, stands it up again: in run cont145 Cal's game had its game over first, and Ann's and Bea's
  games, given Lanz and Sena at full HP from the landmark 790 m away, stood in the lost battle with every character
  of theirs down for three minutes (`mp: Lanz stands again on the game of Cal, 790 m away and out of this battle: down
  here until it ends`).
  Only the characters in the battle hold it: this player's own and those of members whose games are in it (paused
  there included). A member out of range or in no battle here has characters this game's AI only walks: in run cont148
  Bea's Eunie and Taion were down for 18 minutes against an enemy whose HP stood still, while the other members'
  characters stood at their holders' health 200 m away, and no game over came.
  A watcher's game whose battle no member is in counts its enemies as defeated, as a field fight there cannot end
  otherwise. With a story boss in it (FLD_EnemyData CatMain 1) it does so only while a member's story is past its own;
  at the party's story point the battle is lost there too (`mp: no party member is in this game's fight and its player
  only watches; ... story boss t495 is in it, so the fight is the party's own: it is lost here, not won for nobody`).
  In run cont141 the watcher's game entered the story battle alone after the party lost it, won it, and took the
  party's games on to the next scene.
- A healing field (Eunie's Healing Ring) heals the characters that stand in it on the game of the player who laid
  it; their own players receive each tick's heal, without the caster's healing bonuses. A lesson that asks a
  player to stand in the field counts them as inside while those heals arrive.
- The encounter owner rolls enemy drops. Collecting an orb removes it for everyone and gives every party member
  the collector's item and quantity, including bonuses. World items, gold and Ether Cylinders are also shared.
  Info that a game grants itself (a conversation heard, a person who tells it) stays with that game. Some of
  these grants count toward a game flag that a step waits for, and only while that Info is new to the game. Chapter
  3's "Gather up info in Colony 30." waits for four. When every Info was shared, whichever party game finished a
  conversation first gave it to the others, and those games' own hearing counted nothing. In run cont94 the leader's
  count stood at 1 after seven conversations.
- The player who starts an Interlink controls both forms until release. Their partner's player switches to another
  available character or spectates. Both forms share the owner's heat gauge, warning and overheat. The other games
  show the Interlink without moving their own player's control: the native steps that hand control to the fused body,
  to the other form and back to the released character run only on a game that controls one of the pair (its own
  Interlink, or the pair its watcher watches). Before, another member's Interlink took the leader's control for 5 to
  8 seconds. Now a game logs once an Interlink: `mp: the Interlink of Lanz and Sena is not this player's: its control
  switch (main+0x22bedc) is skipped here and control stays with Noah`.
- The initiator chooses the first Chain Attack order. Later turns go to the holder of the character who finished
  the previous order. The HUD displays the picker and their 50-second limit. When the picker's game has been out
  of the Chain Attack for 5 seconds, or makes no choice for 140 seconds, the initiator's game picks the rest of
  that round: `mp: chain attack: Dee has left the Chain Attack in round 3: this game picks the rest of the round`.
  Each choice waits up to 60 seconds for every member's game to play the previous one. A member's game that has
  stood at one choice for 60 seconds while the initiator's went past it leaves the Chain Attack, since the choice it
  waits for is no longer in the initiator's pose (run cont67: Bea's game stayed at round 1's first choice for 11
  minutes while the others were in round 3). After 10 seconds of that, the game logs what it waits for.
  The picker's pose carries the outcomes of its last four choices, so a game that reaches a choice's score after
  the picker's has gone on still finds it. With only the latest outcome on the pose, every Chain Attack against
  Ethel and Cammuravi in run cont142 took over three minutes and the members' games left them.
  Click an order card to select it.
  In MMO controls, select a fighter and use its displayed Art 1–3 binding. The picker supplies TP, score,
  damage ratio and reactivation. The result includes each participant's damage and overkill.
- Each character fights once in a Chain Attack, and the game has room for seven fighters. A member's game can find
  a second actor for a character; it is left out:
  `mp: chain attack: character 2 is not added: a second actor of a fighter (characters 1 2 3 4 5 6 1)`.
- While a tips card or message window of the player's own lesson is on screen during a Chain Attack, their input
  stays theirs, and a lesson step that waits for it to close passes only on their own game.
- Tutorials use the local game's scripted conditions. When a lesson calls for a specific character's Art, their
  holder's action counts for party members on the same lesson and enemy. Each game keeps these actions while it
  is in the party, so a member who reaches that lesson step later, alone with its own copy of the enemy, has it
  completed too. A player who joins the party after the holder's lesson has none of them.
- Each game also tells the party how far its battle lesson has come, and when the lesson ended. Some steps wait on
  one character or on the fight: an Arts gauge recharged, an enemy toppled or dazed, the battle won. When another
  member's game has already passed such a step, it passes on yours two seconds after you reach it, the way the
  lesson itself passes it. This also works when you reach the step later, in your own copy of the fight. A battle
  lesson step ends for a party member after 20 seconds without progress if no other member who holds a playable
  character is in that fight. A member whose own lesson has ended does not count, even if their next battle is
  next to yours. A member who is the only one holding playable characters keeps the step.
- Menu lessons run on each game. The equip lesson ("Have Noah equip your new Bronze Temple Guard") shows Noah on
  every game; where his holder already wears the accessory, choosing it counts as the lesson's equip. A menu
  lesson step is ended for a party member only when it acts on a character another member holds: the Characters
  menu is on that character, and twelve presses of A over 30 seconds did not move the step. That game shows the
  holder's build of the character, and a step that asks for what the build already has is refused without a word.
  The log says `mp: menu lesson 23 ends at step 101 after operation 2: 12 presses of A in 30 s changed nothing on
  character 1, whom Ann holds, ...`. Every other menu lesson is the player's own, as in the single-player game:
  cooking and crafting at a camp, and any step on a character the player holds. A player stuck in one gets one line,
  `mp: menu lesson 24 step 25 (operation 2): ... but the menu is on no character, so the step stays this player's`.
  In run cont41 the cooking lesson (24) was ended on four games, and the players lost it. When your menu closes,
  the game takes up the party's story where a member went on without you.
- The lessons the party's leader has had count as had on every member's game. Each game sends the party its lesson
  flags with its quests: each lesson's "done" flag (20958 plus its index in `SYS_Tutorial`, set as the lesson ends,
  which keeps the lesson from starting again) and the game's named flag groups 6 to 10 (`sys.bdat` table
  `8d9a36b7`), up to flag 21522, where the lessons and menus record what they have shown and opened. A member's game
  sets each of the leader's that it lacks, between lessons, and never clears one. A member's game misses lessons in
  two ways: the catch-up finishes main-story steps without the lessons the leader's game ran on the way, and a menu
  lesson ends at its first step on a character another member holds. In run cont155 the games of Bea, Cal and Dee
  lacked lessons 18, 20 and 23 ("Setting up Arts", "Change someone's class") and flags 21463 and 21464, without
  which the Characters screen shows no Class and no Arts command: at story 1253 their players could neither change a
  class nor set a Master Art. The log says `mp: Ann's game has 14 lesson flags this game lacks (the lessons the party
  had there, and what they opened): set here: 20981 20983 ...`. A player outside the party keeps their own lessons.
- Nearby players at the same story point can join an event a member plays in the field. One rule decides which
  events are joined and how; see [Events in the field](#events-in-the-field). An NPC conversation is each player's
  own: use the local Talk prompt. A member's talk or shop visit moves nobody, and your own takes only your input.
  In a joined scene the starter's dialogue choices and skip input are shared. When the starter skips and is out of the scene while
  a member's game still plays it (that game started it later), the member's game presses the skip button itself,
  as repeated presses of a quarter-second release and a hold of almost twelve seconds: the game does not take a button
  held since the scene's first frames for a press, and a field event's skip wants a longer hold than a movie's (holds
  of 1.75 s in run cont64 and of 5 s in run cont69 left `fev03105010` playing for 20 to 29 s, where unbroken holds
  ended it after 5.7 to 7.8 s). If the
  scene still plays after 20 seconds of that, its controls return to the member, who skips or answers it
  themselves. A member who is spectating joins too, but nobody joins a scene that a spectator's game plays: the
  spectator's game leads with the watched character, so their A reaches whatever that character stands at, and
  their game plays such an event alone. A spectator's view stays with the watched character: when its holder has
  been out of show range on the same map for 3 s in the field, the view goes to them, by Skip Travel to the landmark
  nearest them when they are more than 300 m away. A game that still plays a joined scene 20 seconds after its starter's game
  ended it without a skip logs every guest fiber's call chain, to show what the scene waits for. A skip also ends the scenes the game chains after the skipped
  one, each in a tenth of a second (after Moebius K a skip of 10076 ends 10077 to 10080 as well): the party's
  skip is the starter's, so every member's game ends the same chain. Each game logs every scene's end with its
  length and the buttons held (`mp: story event 10077 ended here after 0.1 s; ...`). A game whose own
  story does not start the scene within half a second has its main-story step finished by the game's quest code,
  which then starts the scene: a scene that follows a finished quest step starts only where that step was
  finished. A member the party went on without (a skipped scene is over in a second) catches up the same way,
  one scene at a time, and never past the member: the scene its quest would start next must set a story point
  (`ScenarioFlag` of evt.bdat) no later than the member's. In run cont39 Bea's game, left at point 1076, finished
  four steps and played the scene of point 1082 while Ann was in the scenes of 1077 to 1081 with the class lesson
  and a boss battle still ahead. A friend who arrives further along in the story pulls nobody forward.
  A catch-up finishes the steps on the way whatever their condition: a battle, a place, a scene, a game flag. A
  step whose condition is a menu action on a character, as "Change Noah's Class to Zephyr" (game flag 305; the
  class lesson, 23, runs for it), is finished without the action and without the lesson: the class is the holder's to change
  on the holder's game, and every other game shows the holder's build. The flag stays clear on the game that caught
  up; what the lesson opens there (the Class and Arts commands) comes with the leader's lesson flags. A main-story step that waits for another quest is played through that quest while it is active. Chapter 2's
  "Complete 'Riku and Manana'" (quest 2 purpose 46, no scene of its own) waits for quest 122, which asks to cook a
  meal (game flag 3619), fetch an item, return to the camp, craft a gem (3620) and equip it on Noah (3621: the menu's
  quest table names gem 12001 and character 1). A member's game joins and catches up through quest 122's steps and
  scenes (sq000302f to sq000305f) as through the main story's. In run cont49 the members cooked and crafted in their
  own games but could not equip the gem, as Noah is his holder's to equip, and the catch-up looked past quest 122
  to Chapter 2's next scene. Now it finishes "Equip the crafted gem." on their games once the leader has gone on,
  and they play sq000305f and the scene of point 1089 (fev02100020) that follows it.
  A step whose task is not one to force, such as fetching an item, stays the player's to do. At the same story point a
  member's game follows the leader's main-story steps 20 seconds after the leader went on, through the tasks safe to
  force only (a battle, a place, a scene, a condition): in run cont69 Ann rested at the Colony 4 Barracks and
  announced the party's departure, and the games of Bea and Cal, who went with her, still asked them to rest there
  nine minutes later (`mp: Ann leads the party at purpose 63 ...; this player goes with the party, so 2 of its
  purposes are finished here`). A spectator's game has
  no steps of its own to do: it follows the party leader's quest steps, also at the same story point (every pose
  carries its game's main-story purpose, and the one that purpose waits for), and every task type is finished for it,
  a crate to open or a person to talk to included. In run cont64 the spectator's game stayed at quest 133's supply
  crate, whose scene no quest step starts, while the party went on five story points. Kept level so, a spectator's
  game plays the scenes of area triggers and event gimmicks where the watched character passes them. One that fell
  behind by such scenes does not get them back: in run cont66 the catch-up took the game of cont64's spectator from
  quest 133's crate to the leader's purpose, while its story point stayed six scenes behind. Each save then keeps
  its own state: a member's has quest 122 done with its rewards, and the meal and the gem only if that player made
  them. Side quests follow the party game furthest along them, the leader's game included: a member whose game took a
  quest further in the party (a scene, a battle won, tasks done) moves every other party game up to there, one scene
  at a time, while what a member brought into the party moves nobody. Only forward along each game's own purpose
  order; of two games that moved at once the one behind follows (`mp_quest_pace` in `runtime/mp_party.c`). In run
  cont415 Bea's game took quest 74 through a battle with Keves soldiers that Ann's, the leader's, then fought again
  from the start. Every two seconds in the field, each game sends the party the
  quests it has finished, as the game's conditions read them (two bits per quest from its `QST_List` flag: 0 not
  begun, 1 active, 2 done). A member's game that still has active a quest the leader's game finished completes its
  remaining steps, up to the next scene, and plays that scene. The next attempt goes on after it, until the quest
  ends with its rewards. Every task type is finished except those on the player's own items: handing items over,
  gathering them, and registering them on a Collectopaedia Card. The quest stops before such a step, and that player
  does it. Quest 120 is the game's Collectopaedia lesson quest. Forced through its gathering and registering in run
  cont73, it started lesson 19 on the members' games, and the lesson held the menu open waiting for a registration
  that no card of theirs could take. A lesson on screen goes first: nothing is finished, and nobody travels, until it
  ends. A quest's scene plays where the quest has it, often on another map. Once no quest is left to follow, a game
  that its scenes moved goes back by Skip Travel to the landmark nearest where it was before. The main story's own
  quests stay with the catch-up above. Quests
  120 and 121 ("Preparing for Battle", "The Hillside Hulk") stayed active on the members' games through every run
  since the Chapter 2 saves (cont70: Bea, Cal and Dee at purposes 719 and 729), as the catch-up had finished the
  main-story steps that waited for them. After a scene it followed, a game logs any difference
  from the starter's story point or flag changes. Event Theater replays stay local. If the story moves the
  leader to another map, **Follow** offers travel to a landmark on that map once you have visited it.
- Nearby party members share the leader's clock and weather. Opening a menu out of combat pauses your own game
  and keeps you out of new encounters until you resume.

### Events in the field

The party treats every event a member's game plays in the field by one rule (`mp_field_event` in
`runtime/mp_party.c`). The rule looks only at the event's kind, which comes from the game's own data, never from the
event's name:

| Kind | Told by | Started by | Another party game at the member's story point |
|---|---|---|---|
| Talk | the talk list (`tlk`, `ask`), or a quest-list name ending in `t` | each player, with the Talk prompt | does nothing: the talk, its shop and its choices belong to its player |
| Quest step | a QST_Purpose names it as its CallEventA | the game's quest | joins while its own quest leads to that step, else stays |
| Quest step (talk) | the talk of a quest's talk task plays it (see below) | the player's talk with the task's person | joins while its own quest is at that purpose with the talk not had, else as a scene |
| Gimmick event | a GMK_Event row names it (cooperation spots and others) | any member at the gimmick's spot | joins while its own gimmick still waits for the event, else stays |
| Scene | any other story event | the game's story | joins |

A talk task plays its scene from the talk, not from the purpose's event column. The person the task names
(QST_TaskTalk TargetID, an FLD_NpcList row) has a list of talks (fld.bdat tables `af0efb79` and `7e160e76`), each an
event with the condition under which the person holds it; the entry whose condition is "this purpose active" is the
purpose's talk, and the talk links to its scene (evt.bdat `linkID`). A talk task's own EventID names its scene too.
Quest 85 "A Twist of Fate", purpose 509: the Armory Pilot's entry for "purpose 509 in state 1" is the talk
`tq001102t`, which links to `tq001103`, then `tq001104` and `tq001105f`. In run cont418 Ann's game played `tq001103`
after her talk and the members' games, finding a scene nothing starts that sets no story point, played nothing. A game
whose quest is at that talk purpose now joins: it finishes the purpose and asks for the scene by name, and the scenes
linked after it follow (`talk_join`, `quest_path_finish` in `runtime/mp_sync.c`). The quest catch-up
(`quests_progress`, `quests_follow`, `quest_step_complete`) treats such a talk as an event column: the way stops
there, the purpose is finished and its scene played, once per game (`mp_talk_seen`). A talk that plays no scene, only
lines, is finished as any other task, and a scene that sets a story point stays the story's (`scene_ask`).
The catch-up plays a Reach or Gimmick step's scene the same way: purpose 510 is a Reach task on the event gimmick
`defba544` at the Module Warehouse, which plays `tq001106f` as the player walks in (`step_scene`). Only the event
gimmicks of the map a game is on are loaded, so that scene is known once the game is on map 28. The talk's chain is
what takes the player there: `tq001104` plays on map 28 and leaves the game there, and map 28 is reached only through
it. Follow does not help here: it travels only to a map the member's game has visited (`been_to` in
`runtime/mp_game.c`). In run cont418 the members' games never played the chain and stayed on map 18 by the Armory
Pilot.

A game at another story point never joins. To join, the game moves its leader to where the member started the
event and plays its own copy of the event there, with the starter's presses and skip. For a quest step, the game's
quest code first finishes the step. For a gimmick event, the game's own gimmick starts the event. For any other
scene, the story's own trigger starts it: a treasure box that plays a party scene, such as quest 133's supply
drop (`gev_tbox_coop_01`), opens when the moved member presses A at their own box. Such a scene has no named entry in
the game's event queue, so the starter's game reports the name of the event player that plays it (`mp_story_share` in
`runtime/mp_sync.c`); a bare id would make the others wait for a name. Each game's event writes that game's flags, gimmick states, moved map parts
and party places, so nothing is copied from one game to another: the game changes them only as the event's commands
say. A member who played an event in an earlier session has a gimmick that no longer waits, or a quest past the
step, and stays where they are. A member who arrives later finds their own gimmick still waiting and plays the event
when they reach its spot. Players outside the party are never moved, and their gimmicks start as in the
single-player game.

Event gimmicks on a point. Every `gev_gmk_coop_*` gimmick stands on a place of shape 1, a point, and the game builds
no trigger area for it. In run cont36 (story 1073, `gev_gmk_coop_ma01a_0170`, the boulders), the event went on
standby on every party game, and none of them started it while their players stood within 1.4 m of the spot for
twelve minutes. The solo player's game started it two seconds after she reached the spot. A party game therefore
starts such a gimmick itself when its leader stands still within 4 m of the spot for three seconds (0.2 s when the
game moved the leader there for a member). It uses the gimmick's own start, which checks the gimmick's condition and
makes its access report. If the gimmick's manager still holds the request six seconds later, the log names the check
that refuses it. Some point gimmicks have a start of their own that does come in a party, and a leader who walks past
the spot is left to it. The Keves Castle hangar's cargo lift (`gev_gimmick_ma09a_castle_001`) is one: the leader's
own game starts it as she walks onto the lift. In run cont159 a one-second count started it from 3.9 m away while she
walked past, before her game did, and the event left a wall across the lift that nobody could pass.

Access points. The game passes A at an access point (an ether channel, a collection point, a container, a gimmick
started with A) to the gimmick only while its gimmick event manager holds no request. A request lasts from a gimmick's
start until its event ends. In run cont38, A at the ether channel of quest 121 did nothing on the leader's game for
fifteen minutes. A solo player's game harvested the same channel at the first press. The quest's next event
(`sq000204f`) had been on standby when a battle began there, and the battle dropped it while it was loading.
A party game now checks the gate at each A press in the field and logs a press the game drops, with the request
that holds it. If the request has been held for 8 seconds in a free field (no battle, pause or event that loads
or plays), the game lets it go and the next press reaches the access point:
`mp: A was pressed at an access point while the gimmick event manager held the request ...: the request is let go`.

Cases that keep their own handling:

- A gimmick with an access point (GMK_Event Target 1, started with A) or with its own trigger area: the game starts
  it for the player who presses or enters. The rule above only joins the other members to it.
- A gimmick that plays no event (a door, a ladder, a chest, a collection point): it stays each game's own. Its items
  are shared like any pickup.
- Event Theater replays stay local, and a battle that a scene starts follows the battle rules above.

See the [controls guide](controls.md#mmo-controls) for mouse, keyboard and gamepad bindings.

## Protocol and animation

Protocol v1 uses little-endian fields. TCP frames start with a 32-bit length and an 8-bit message type. The relay
provides a UDP session cookie over TCP. A player entering a map or joining a party receives the latest poses.
The message definitions are in [runtime/mp.h](../runtime/mp.h).

| Update | Delivery |
|---|---|
| Position, facing, clip phase and movement speed | Latest timestamped motion sample over UDP when available |
| Field, roster or Interlink form changes and corrections over 8 metres | Full TCP pose establishing a new motion baseline |
| First stop after moving | Final position over TCP |
| Attacks, cancellations, hits, pickups, defeats, tutorials, story and Chain Attack decisions | Reliable TCP messages |

Each client estimates its offset to the relay clock from the shortest of eight recent round trips. Position, facing
and clip phase use the same presentation time. Stable delivery adds no intentional buffer. Jitter can add up to
33 ms, and extrapolation also stops at 33 ms. A teleport or change of owner clears movement history;
a change of owner is shown as a short glide or a fade (see "Who you see").
Small phase errors adjust playback speed. Large field corrections seek the track. XC3 evaluates bones and blending
locally. In battle each accepted action carries its target and sequence number, including repeated Arts and
cancellations. XC3 plays the hit markers. Chain Attacks and scripted scenes take control of their actors and camera.

For the tests, see [building.md](building.md#checks). The networking design draws on
[snapshot interpolation](https://gafferongames.com/post/snapshot_interpolation/),
[clock filtering](https://www.rfc-editor.org/rfc/rfc5905.html#section-10) and
[Photon's animation synchronization guide](https://doc.photonengine.com/fusion/v2/concepts-and-patterns/animation).

### Automated two-game tests

Use `XC3_MP_INVITE=<name>[,name...]` on the host and `XC3_MP_ACCEPT=1` on joiners to form a party.
`XC3_MP_TRADE="<want> <give>..."`, `XC3_MP_HAS=<bits>`, `XC3_MP_FOLLOW=1` and `XC3_MP_WATCH=1` exercise
trades, roster allocation, travel and spectator switching. `XC3_MP_TRADE` wants remain active for the whole run. Before
the player invites or accepts, the test sends every want to the relay. The party then gives the player each wanted
character that is present and that no other member chose by a trade, a gift or a want, instead of a fair share of the
others, and claims each wanted character that is absent. In a party, for each want, the test asks for it once while
no member's game has the character, which claims it. For battle and story tests, use `XC3_MP_LURE=<frame>`,
`XC3_MP_TOUGH=1`, `XC3_MP_AUTOPILOT=1`, `XC3_MP_LINK=<slot>`, `XC3_MP_CHAIN=<ticks>`,
`XC3_MP_TUTORIAL=<id>` (after 600 ticks of battle; `<id>f` after 600 ticks in the field) or `XC3_MP_EVENT=<name>`.
`XC3_FLAG_WATCH=21463,21129-21140` logs each change of those 1-bit game flags with the story point, the lesson and
its step, and whether an event is on stage. `XC3_NAV_PATH=<file>` follows waypoints from
`tools/nav_path.py`. `XC3_NAV_LOG=1` logs the player's position.
