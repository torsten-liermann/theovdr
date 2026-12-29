// SPDX-License-Identifier: GPL-2.0-only
package svdrp

import (
	"time"
	_ "time/tzdata" // Embed IANA timezone database so Europe/Berlin works without /usr/share/zoneinfo or TZ.
)

// BerlinLoc is Germany's fixed local timezone (Europe/Berlin, CET/CEST),
// completely independent of the POSIX TZ environment variable.
var BerlinLoc = mustLoadBerlin()

func mustLoadBerlin() *time.Location {
	loc, err := time.LoadLocation("Europe/Berlin")
	if err != nil {
		panic("svdrp: eingebettete Zeitzone Europe/Berlin nicht ladbar: " + err.Error())
	}
	return loc
}

func init() {
	// Pin Go's process-wide local timezone to Europe/Berlin regardless of TZ.
	time.Local = BerlinLoc
}

// GermanNow returns the current time in Germany (Europe/Berlin).
func GermanNow() time.Time {
	return time.Now().In(BerlinLoc)
}

// GermanUnix converts a Unix timestamp (seconds) into Germany's local time (Europe/Berlin).
func GermanUnix(sec int64) time.Time {
	return time.Unix(sec, 0).In(BerlinLoc)
}
