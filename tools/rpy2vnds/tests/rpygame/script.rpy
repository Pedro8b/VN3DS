# Source-only Ren'Py test game for rpy2vnds (no .rpyc).
define e = Character("Eileen", image="eileen")
define bee = Character("Bee", callback=partial(voice, "bee"))
define audio.theme = "theme.ogg"
default score = 0
default persistent.seen = False

image bg room = "room.png"
image eileen happy = "eileen happy.png"
image eileen sad = "eileen sad.png"
image eileen small = Transform("eileen happy.png", zoom=0.5)

transform slightleft:
    xalign 0.25 yalign 1.0

transform slide:
    xalign 0.0
    linear 1.0 xalign 1.0

screen town_map():
    modal True
    imagebutton auto "map_park_%s.png" action Jump("bad_end")
    textbutton _("Stay home"):
        xalign 0.5
        action [SetVariable("score", 1), Return("home")]

label start:
    scene bg room with fade
    play music theme fadein 1.0
    show eileen happy at left
    with dissolve
    e "Hello, this line
       spans two lines."
    e sad "Now I'm sad. 50\% off, {b}bold{/b}."
    $ score += 5
    call .check
    """
    First monologue paragraph.

    Second monologue paragraph.
    """
    menu:
        e "Pick one."
        "Good" if score > 3:
            $ score = 10
        "Bad":
            jump bad_end
    if score == 10 and not persistent.seen:
        "Score is [score]."
    elif score > 10:
        "Too high."
    else:
        "Too low."
    python:
        a = 3
        b = a * 2 + (1 - a + 3)
        if b > 5 and a in (1, 3):
            msg = "yes"
        elif b == 0:
            msg = "zero"
        else:
            msg = "no"
        name = renpy.input("Name?", default="Kim")
        renpy.notify("ignored")
    "b=[b] [msg] [name]"
    $ d = renpy.random.randint(1, 1); ok = not (d != 1)
    if renpy.seen_label("bad_end") or not ok:
        "seen"
    "d=[d] ok=[ok]"
    $ persistent.seen = True
    show eileen happy at slightleft
    show eileen sad at slide
    show eileen small at right
    show eileen happy:
        xpos 100 ypos 0.5 xanchor 0 yanchor 0.0
    "Moved."
    call screen town_map
    if _return == "home":
        "Home, score [score]."
    hide eileen
    jump qte_part

init python:
    import random
    from functools import partial
    def voice(who, event, **kwargs):
        if who == "bee":
            snd = "theme.ogg"
        if event == "show":
            renpy.sound.play(snd, loop=True)
    def PickKey():
        keys = ["A"]
        return keys[random.randint(0, len(keys)-1)]

label .check:
    "Checking [score]."
    return

label bad_end:
    "Bad end."
    return

label qte_part:
    show text "Chapter two" with dissolve
    hide text
    $ pick = PickKey()
    call screen qte
    label qte_miss:
        "Missed."
    label qte_hit:
        "Hit [pick]."
        bee "Bzz."
    # a quick time event screen written inside a label
    screen qte:
        add "[pick].png"
        $ k = "K_" + pick.lower()
        key k action Jump("qte_hit")
        timer 2 action Jump("qte_miss")
    "The end."
    return

