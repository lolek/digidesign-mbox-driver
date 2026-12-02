-- Uninstall Mbox Driver: removes the driver without using Terminal.
set scriptPath to "/Library/Application Support/MboxDriver/uninstall.sh"

try
	do shell script "test -f " & quoted form of scriptPath
on error
	display dialog "The Mbox driver does not seem to be installed." buttons {"OK"} default button "OK" with icon note
	return
end try

display dialog "Remove the Mbox driver from this Mac?" & return & return & "The macOS audio service will restart, so audio will stop for a moment." buttons {"Cancel", "Uninstall"} default button "Uninstall" cancel button "Cancel" with icon caution

do shell script "/bin/bash " & quoted form of scriptPath with administrator privileges

display dialog "The Mbox driver has been removed." buttons {"OK"} default button "OK" with icon note
