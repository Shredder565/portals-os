# a window with classic and themed widgets; the test types into it and clicks, and looks at the pixels
wm title . "Tk on Portals"
wm geometry . +100+100
entry .e
button .b -text "Press me" -width 30 -height 3 -command {puts "button pressed"}
canvas .c -width 300 -height 120 -background white -highlightthickness 0
.c create oval 10 10 90 90 -fill orange -outline black
.c create polygon 120 90 160 20 200 90 -fill green
.c create rectangle 210 20 290 100 -fill blue
ttk::progressbar .p -value 60 -length 250
ttk::combobox .m -values {one two three}; .m set one
pack .c .e .p .m .b -pady 4
bind .e <Return> {puts "entry=[.e get]"; focus -force .b}
bind .b <Key-q> {puts "bye"; exit 5}
focus -force .e
tkwait visibility .c
after 2000 {puts "tk ready [info patchlevel] b=[winfo rootx .b],[winfo rooty .b] c=[winfo rootx .c],[winfo rooty .c]"}
