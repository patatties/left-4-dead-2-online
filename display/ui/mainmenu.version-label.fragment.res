	// Own control, inserted by tools/Build-DisplayOverlay.ps1 as the last child of the
	// main menu frame (resource/ui/l4d360ui/mainmenu.res). The version token is replaced
	// at build time with e.g. "mod v0.1.0-dev+a1b2c3d".
	// "r310" = left edge 310 units from the right screen edge; wide 300 + east alignment
	// puts the text 10 units from the right edge. "r16" = 16 units from the bottom.
	"LblModVersion"
	{
		"ControlName"			"Label"
		"fieldName"				"LblModVersion"
		"xpos"					"r310"
		"ypos"					"r16"
		"zpos"					"100"
		"wide"					"300"
		"tall"					"12"
		"autoResize"			"0"
		"pinCorner"				"0"
		"visible"				"1"
		"enabled"				"1"
		"tabPosition"			"0"
		"textAlignment"			"east"
		"labelText"				"@MOD_VERSION_TEXT@"
		"Font"					"DefaultVerySmall"
		"fgcolor_override"		"255 255 255 110"
		"noshortcutsyntax"		"1"
	}
