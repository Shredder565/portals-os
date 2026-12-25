puts "tcl [info patchlevel] $tcl_platform(os) [expr {6*7}]"
puts [clock format 0 -gmt 1]
puts [exec cmd /c echo from cmd]
set f [open C:/t.txt w]; puts $f "zeile"; close $f; puts [file size C:/t.txt]
set s [socket -server {apply {{c a p} {puts $c hi; close $c}}} -myaddr 127.0.0.1 0]
set c [socket 127.0.0.1 [lindex [fconfigure $s -sockname] 2]]
fconfigure $c -blocking 0; fileevent $c readable {puts "got [gets $c]"; set done 1}; vwait done; puts bye
