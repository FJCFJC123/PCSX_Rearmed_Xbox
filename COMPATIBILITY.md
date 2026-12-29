# Game compatibility

Results reported so far for PCSX-ReARMed on the original Xbox. This page is
generated from [`compatibility/games.csv`](compatibility/games.csv); do not edit
it by hand. See [Reporting a game](#reporting-a-game) to add a result.

A searchable, sortable version is at
<https://fjcfjc123.github.io/PCSX_Rearmed_Xbox/docs/>.

## Summary

| Status | Games | Meaning |
|--------|------:|---------|
| Playable | 43 | Works. At most small menu glitches or a required setting, as noted. |
| Boots | 50 | Starts, but has problems, from small glitches to being unplayable. See the notes. |
| Broken | 6 | Does not start, or freezes or crashes early. |
| **Total tested** | **99** | |

Most common problems:

| Tag | Games | Meaning |
|-----|------:|---------|
| `rendering` | 37 | wrong or missing graphics |
| `menu-flicker` | 12 | menus flash or flicker |
| `performance` | 9 | low or uneven frame rate |
| `input` | 7 | controller input |
| `freeze` | 4 | freezes the game or the console |
| `audio` | 3 | wrong or missing sound |
| `disc` | 1 | disc reading or disc detection |
| `memcard` | 1 | memory card problems |
| `memory` | 1 | runs out of, or close to, console memory |
| `settings` | 1 | needs a non-default setting |

## Games

| Title | Serial | Region | Status | Problems | Notes | Tested with |
|-------|--------|--------|--------|----------|-------|-------------|
| Ace Combat 2 | SLPS-00830 | NTSC-J | Playable | `rendering` | Small menu glitches |  |
| Akumajou Dracula X - Gekka no Yasoukyoku | SLPM-86023 | NTSC-J | Boots | `input` | No controller input |  |
| Alundra | SCPS-10035 | NTSC-J | Boots | `input` | No controller input |  |
| Ape Escape | SCUS-94423 | NTSC-U | Playable |  |  |  |
| Arkanoid R 2000 | SLPM-86262 | NTSC-J | Boots | `input`, `rendering` | No controller input and nothing renders |  |
| Armored Core - Project Phantasma | SLUS-00670 | NTSC-U | Playable |  |  |  |
| Army Men - Air Attack | SLUS-00913 | NTSC-U | Boots | `menu-flicker` | Menus flash |  |
| Biohazard - Gun Survivor | SLPS-02553 | NTSC-J | Boots | `rendering` | Frames stop being shown while audio continues |  |
| Biohazard 3 - Last Escape | SLPS-02300 | NTSC-J | Boots | `rendering` | Texture issues in the side bars |  |
| Blade | SLUS-01215 | NTSC-U | Boots | `performance` | Low frame rate |  |
| Board Game - Top Shop | SLUS-01333 | NTSC-U | Boots | `rendering` | Menu options do not render |  |
| Breath of Fire III | SLPS-00990 | NTSC-J | Boots | `input` | No controller input |  |
| Calcolo! | SLPS-01071 | NTSC-J | Boots | `rendering` | Nothing renders |  |
| Chocobo Racing - Genkai e no Road | SLPS-01951 | NTSC-J | Boots | `freeze` | Menus loop when choosing options. The console froze while loading |  |
| Chou Jikuu Yousai Macross - Ai Oboete Imasu ka | SLPS-02005 | NTSC-J | Broken | `rendering` | Black screen |  |
| Chrono Trigger | SLPS-02364 | NTSC-J | Boots | `menu-flicker` | Some menu flicker. May have other bugs |  |
| Command & Conquer - Red Alert | SLUS-00431 | NTSC-U | Boots | `input` | No controller input |  |
| Crash Bandicoot | SCUS-94900 | NTSC-U | Playable | `rendering` | Small menu glitches |  |
| Crash Bandicoot - Warped | SCUS-94244 | NTSC-U | Playable |  |  |  |
| Crash Bandicoot 2 - Cortex Strikes Back | SCES-00967 | PAL | Playable |  |  |  |
| Crash Bash | SCUS-94570 | NTSC-U | Playable |  | Four players tested with a multitap in port 1 |  |
| CTR - Crash Team Racing | SCUS-94426 | NTSC-U | Boots | `rendering` | Intro text flickers |  |
| Delta Force Urban Warfare | SLUS-01429 | NTSC-U | Boots | `performance` | Frame rate on the low side |  |
| Dino Crisis | SLPS-02180 | NTSC-J | Boots | `rendering` | Texture issues in the side bars |  |
| Dino Crisis 2 | SLPM-86627 | NTSC-J | Boots | `rendering` | Main menu texture issue. Texture issues in the side bars |  |
| Disney's 102 Dalmatians - Puppies to the Rescue | SLUS-01152 | NTSC-U | Playable | `rendering` | Small menu glitches |  |
| Disney-Pixar Toy Story 2 - Buzz Lightyear to the Rescue! | SLUS-00893 | NTSC-U | Boots | `rendering` | Textures show in the side bars |  |
| Dragon Ball GT - Final Bout | SLUS-00493 | NTSC-U | Boots | `performance` | Small frame-rate hitches |  |
| Dragon Quest Monsters 1 & 2 - Hoshifuri no Yuusha to Bokujou no Nakama-tachi | SLPM-87050 | NTSC-J | Playable |  |  |  |
| Driver - You Are the Wheelman | SLUS-00842 | NTSC-U | Boots | `memcard` | Memory card behaviour needs checking |  |
| Driver 2 | SLUS-01161 | NTSC-U | Playable |  |  |  |
| Dune 2000 | SLUS-00973 | NTSC-U | Boots | `menu-flicker`, `rendering` | Main menu flickers, videos have texture issues in the side bars, and rendering is lost when gameplay loads |  |
| Extreme 500 | SLES-02220 | PAL | Broken | `freeze`, `rendering`, `memory` | Freezes the console, including when idle at the main menu. The main menu shows only one quadrant and the region select background is split (out of memory) |  |
| Final Fantasy Anthology - Final Fantasy V | SLUS-00879 | NTSC-U | Boots | `menu-flicker` | The memory card selection screen flashes |  |
| Final Fantasy II | SLPS-03502 | NTSC-J | Playable |  |  |  |
| Fluid | SCES-00985 | PAL | Boots | `rendering` | Flickers once a mission starts: a stale frame flashes over about 40% of the screen |  |
| From TV Animation One Piece - Grand Battle! | SLPS-03164 | NTSC-J | Playable |  |  |  |
| From TV Animation One Piece - Grand Battle! 2 | SLPS-03408 | NTSC-J | Playable |  |  |  |
| G Darius | SLPS-01348 | NTSC-J | Playable |  |  |  |
| Gran Turismo | SCUS-94194 | NTSC-U | Playable |  |  |  |
| Grand Theft Auto 2 | SLUS-00789 | NTSC-U | Playable | `rendering` | Small menu glitches |  |
| Groove Adventure Rave - Yuukyuu no Kizuna | SLPM-87011 | NTSC-J | Boots | `menu-flicker`, `rendering` | Menus do not render or flicker, gameplay seems fine |  |
| Gundam Battle Assault 2 | SLUS-01418 | NTSC-U | Boots | `menu-flicker`, `performance` | Menus flash. Single-digit frame rate when fighting |  |
| Harvest Moon - Back to Nature | SLUS-01115 | NTSC-U | Playable |  |  |  |
| Houshin Engi - Aizouban | SLPM-86209 | NTSC-J | Boots | `input`, `audio` | Input is only partly recognised and cutscene audio is missing. The disc image used may be bad |  |
| Hunter x Hunter - Maboroshi no Greed Island | SLPM-86651 | NTSC-J | Boots | `menu-flicker`, `rendering` | Main menu flashes and nothing renders in gameplay |  |
| Hyakujuu Sentai GaoRanger | SLPS-03353 | NTSC-J | Boots | `rendering` | Only one character renders and nothing else |  |
| Initial D | SLPS-01793 | NTSC-J | Boots | `rendering` | Menu options are missing and nothing seems to render in game |  |
| J.League Jikkyou Winning Eleven 2000 2nd | SLPM-86668 | NTSC-J | Playable |  |  |  |
| Jim Henson's Bear in the Big Blue House | SLUS-01524 | NTSC-U | Playable |  |  |  |
| Kamen Rider Kuuga | SLPS-03090 | NTSC-J | Playable |  |  |  |
| Kamen Rider Ryuuki | SLPS-03495 | NTSC-J | Playable |  |  |  |
| Kaze no Klonoa - Door to Phantomile | SLPS-01010 | NTSC-J | Boots | `audio` | Audio stutter |  |
| King of Bowling 2 - Professional Hen | SLPS-01541 | NTSC-J | Playable |  |  |  |
| Langrisser IV & V - Final Edition | SLPS-01819 | NTSC-J | Playable |  |  |  |
| LEGO Racers | SLUS-00581 | NTSC-U | Playable | `settings` | Needs System > PS1 CPU set above Normal. 1.25x recommended |  |
| London Racer | SLES-02694 | PAL | Broken | `rendering` | Black screen |  |
| Madden NFL 2005 | SLUS-01584 | NTSC-U | Broken | `freeze` | Freezes at the EA screen |  |
| Magical Hoppers | SLPS-00737 | NTSC-J | Playable |  |  |  |
| Medal of Honor | SLUS-00974 | NTSC-U | Playable |  |  |  |
| Medal of Honor - Underground | SLES-03124 | PAL | Broken | `rendering` | Nothing renders except one loading screen |  |
| Mortal Kombat Trilogy | SLUS-00330 | NTSC-U | Boots | `menu-flicker`, `rendering` | Menus and gameplay blink |  |
| Need for Speed III - Hot Pursuit | SLUS-00620 | NTSC-U | Broken | `disc` | Stops at "Please insert CD" |  |
| Oda Nobunaga Den | SLPS-01595 | NTSC-J | Playable |  |  |  |
| Pac-Man World 20th Anniversary | SCES-00934 | PAL | Boots | `menu-flicker` | Some menu flashing |  |
| Pepsiman | SLPS-01762 | NTSC-J | Boots | `menu-flicker` | Menus flash, gameplay is fine |  |
| Poitter's Point 2 - Sodom no Inbou | SLPM-86061 | NTSC-J | Boots | `rendering` | The picture bounces |  |
| Q-bert | SLUS-00904 | NTSC-U | Playable |  |  |  |
| R4 - Ridge Racer Type 4 | SLUS-00797 | NTSC-U | Boots | `performance` | Frame rate on the low side |  |
| Ridge Racer | SCES-00001 | PAL | Playable |  |  |  |
| SD Gundam Eiyuuden - Daikessen!! Knight vs. Musha | SLPS-03145 | NTSC-J | Playable |  |  |  |
| Silent Hill | SLPM-86192 | NTSC-J | Playable | `rendering` | Small menu glitches |  |
| Simple Character 2000 Series Vol. 08 - Kagaku Ninjatai Gatchaman - The Shooting | SLPS-03444 | NTSC-J | Playable |  |  |  |
| Soeldnerschild Special | SLPS-01319 | NTSC-J | Boots | `rendering` | Rendering problems |  |
| Soul Edge | SLPS-00555 | NTSC-J | Boots | `performance` | Frame rate on the low side |  |
| Spyro - Year of the Dragon | SCUS-94467 | NTSC-U | Playable |  |  |  |
| Street Fighter Collection | SLUS-00423 | NTSC-U | Boots | `rendering` | Flickering or blank picture |  |
| Street Fighter EX Plus Alpha | SLUS-00548 | NTSC-U | Boots | `audio` | Audio stutter |  |
| Suikoden II | SLUS-00958 | NTSC-U | Boots | `menu-flicker` | Menus flicker, gameplay is fine |  |
| Super Robot Taisen F | SLPS-01727 | NTSC-J | Boots | `performance` | Dialogue boxes cause frame-rate drops, gameplay is fine |  |
| SuperLite 1500 Series - Cyber Daisenryaku - Shutsugeki! Haruka Tai | SLPM-86580 | NTSC-J | Boots | `rendering` | Nothing renders |  |
| SuperLite 1500 Series - Maerchen Adventure - Cotton 100% | SLPM-87211 | NTSC-J | Boots | `rendering` | Menus are blank, the game itself renders |  |
| Syphon Filter 3 | SCUS-94640 | NTSC-U | Boots | `performance`, `rendering` | Low frame rate and the picture bounces |  |
| Tekken | SLUS-00006 | NTSC-U | Playable | `rendering` | Small menu glitches |  |
| Tekken 2 | SLUS-00213 | NTSC-U | Boots | `rendering` | Menu glitches, gameplay is good |  |
| Tekken 3 | SLPS-01300 | NTSC-J | Playable |  |  |  |
| Tenchu - Stealth Assassins | SLUS-00706 | NTSC-U | Boots | `rendering` | Menus are fine, gameplay does not render |  |
| Test Drive Off-Road | SLUS-00396 | NTSC-U | Playable | `rendering` | Small menu glitches |  |
| The King of Fighters '96 | SLPS-00834 | NTSC-J | Playable |  |  |  |
| Tom and Jerry in House Trap | SLUS-01191 | NTSC-U | Boots | `freeze` | The game freezes (the console does not) |  |
| Tony Hawk's Pro Skater 4 | SLUS-01485 | NTSC-U | Playable |  |  |  |
| Twisted Metal 2 | SCUS-94306 | NTSC-U | Boots | `input`, `menu-flicker`, `rendering` | No controller input, menus flicker, and the splash screen renders on half of the screen |  |
| Twisted Metal III | SCUS-94249 | NTSC-U | Playable |  |  |  |
| Ultraman - Fighting Evolution | SLPS-01248 | NTSC-J | Boots | `performance` | Low frame rate |  |
| Vagrant Story | SLPS-02377 | NTSC-J | Playable |  |  |  |
| WipEout | SIPS-60003 | NTSC-J | Playable |  |  |  |
| World Soccer Jikkyou Winning Eleven 4 | SLPM-86291 | NTSC-J | Playable |  |  |  |
| Yu-Gi-Oh! Forbidden Memories | SLUS-01411 | NTSC-U | Playable |  |  |  |
| Zanac x Zanac | SLPS-03354 | NTSC-J | Boots | `rendering` | Blank picture |  |

## By status

**Playable (43):** Ace Combat 2; Ape Escape; Armored Core - Project Phantasma; Crash Bandicoot; Crash Bandicoot - Warped; Crash Bandicoot 2 - Cortex Strikes Back; Crash Bash; Disney's 102 Dalmatians - Puppies to the Rescue; Dragon Quest Monsters 1 & 2 - Hoshifuri no Yuusha to Bokujou no Nakama-tachi; Driver 2; Final Fantasy II; From TV Animation One Piece - Grand Battle!; From TV Animation One Piece - Grand Battle! 2; G Darius; Gran Turismo; Grand Theft Auto 2; Harvest Moon - Back to Nature; J.League Jikkyou Winning Eleven 2000 2nd; Jim Henson's Bear in the Big Blue House; Kamen Rider Kuuga; Kamen Rider Ryuuki; King of Bowling 2 - Professional Hen; Langrisser IV & V - Final Edition; LEGO Racers; Magical Hoppers; Medal of Honor; Oda Nobunaga Den; Q-bert; Ridge Racer; SD Gundam Eiyuuden - Daikessen!! Knight vs. Musha; Silent Hill; Simple Character 2000 Series Vol. 08 - Kagaku Ninjatai Gatchaman - The Shooting; Spyro - Year of the Dragon; Tekken; Tekken 3; Test Drive Off-Road; The King of Fighters '96; Tony Hawk's Pro Skater 4; Twisted Metal III; Vagrant Story; WipEout; World Soccer Jikkyou Winning Eleven 4; Yu-Gi-Oh! Forbidden Memories

**Boots (50):** Akumajou Dracula X - Gekka no Yasoukyoku; Alundra; Arkanoid R 2000; Army Men - Air Attack; Biohazard - Gun Survivor; Biohazard 3 - Last Escape; Blade; Board Game - Top Shop; Breath of Fire III; Calcolo!; Chocobo Racing - Genkai e no Road; Chrono Trigger; Command & Conquer - Red Alert; CTR - Crash Team Racing; Delta Force Urban Warfare; Dino Crisis; Dino Crisis 2; Disney-Pixar Toy Story 2 - Buzz Lightyear to the Rescue!; Dragon Ball GT - Final Bout; Driver - You Are the Wheelman; Dune 2000; Final Fantasy Anthology - Final Fantasy V; Fluid; Groove Adventure Rave - Yuukyuu no Kizuna; Gundam Battle Assault 2; Houshin Engi - Aizouban; Hunter x Hunter - Maboroshi no Greed Island; Hyakujuu Sentai GaoRanger; Initial D; Kaze no Klonoa - Door to Phantomile; Mortal Kombat Trilogy; Pac-Man World 20th Anniversary; Pepsiman; Poitter's Point 2 - Sodom no Inbou; R4 - Ridge Racer Type 4; Soeldnerschild Special; Soul Edge; Street Fighter Collection; Street Fighter EX Plus Alpha; Suikoden II; Super Robot Taisen F; SuperLite 1500 Series - Cyber Daisenryaku - Shutsugeki! Haruka Tai; SuperLite 1500 Series - Maerchen Adventure - Cotton 100%; Syphon Filter 3; Tekken 2; Tenchu - Stealth Assassins; Tom and Jerry in House Trap; Twisted Metal 2; Ultraman - Fighting Evolution; Zanac x Zanac

**Broken (6):** Chou Jikuu Yousai Macross - Ai Oboete Imasu ka; Extreme 500; London Racer; Madden NFL 2005; Medal of Honor - Underground; Need for Speed III - Hot Pursuit

## Reporting a game

Results from other consoles and other discs are welcome, including for games
already listed.

- **Easiest:** open a *Compatibility report* issue on GitHub and fill in the form.
- **Or send a pull request** that adds or updates one line in
  `compatibility/games.csv`, then run `python tools/compat.py` to rebuild this page.

The serial is the code on the disc case or spine, such as `SLUS-00493`. The emulator's
game list also matches covers by it. Please say which build you tested and whether
you used a BIOS file or the built-in HLE BIOS, since both change results.
