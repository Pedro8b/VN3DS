# Source-only Ren'Py test game for rpy2vnds (no .rpyc).
define e = Character("Eileen", image="eileen")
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
    $ persistent.seen = True
    show eileen happy at slightleft
    show eileen sad at slide
    show eileen small at right
    show eileen happy:
        xpos 100 ypos 0.5 xanchor 0 yanchor 0.0
    "Moved."
    hide eileen
    "The end."
    return

label .check:
    "Checking [score]."
    return

label bad_end:
    "Bad end."
    return
