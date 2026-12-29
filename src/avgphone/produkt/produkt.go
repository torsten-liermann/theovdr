// SPDX-License-Identifier: GPL-2.0-only
// Package produkt loads product name, version, subtitle and repository address
// exclusively from the single source of truth (produkt.json or build ldflags).
package produkt

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
)

// Build-time overrides injected via -ldflags="-X ..." from produkt.json.
var (
	Name        string
	Slug        string
	Subtitle    string
	Version     string
	Repo        string
	DatenDir    string
	DatenBranch string
)

type jsonDoc struct {
	Name        string `json:"name"`
	Slug        string `json:"slug"`
	Subtitle    string `json:"subtitle"`
	Version     string `json:"version"`
	Repo        string `json:"repo"`
	DatenDir    string `json:"daten_dir"`
	DatenBranch string `json:"daten_branch"`
}

func init() {
	if Name != "" && Repo != "" && Version != "" {
		return
	}
	loadFromDisk()
}

func loadFromDisk() {
	var candidates []string
	if env := strings.TrimSpace(os.Getenv("PRODUKT_JSON")); env != "" {
		candidates = append(candidates, env)
	}
	candidates = append(candidates, "/etc/produkt.json")
	if cwd, err := os.Getwd(); err == nil {
		dir := cwd
		for i := 0; i < 6; i++ {
			candidates = append(candidates,
				filepath.Join(dir, "produkt.json"),
				filepath.Join(dir, "design", "produkt.json"),
				filepath.Join(dir, "src", "design", "produkt.json"),
			)
			parent := filepath.Dir(dir)
			if parent == dir {
				break
			}
			dir = parent
		}
	}
	for _, p := range candidates {
		raw, err := os.ReadFile(p)
		if err != nil {
			continue
		}
		var doc jsonDoc
		if json.Unmarshal(raw, &doc) != nil || strings.TrimSpace(doc.Name) == "" {
			continue
		}
		if Name == "" {
			Name = strings.TrimSpace(doc.Name)
		}
		if Slug == "" {
			Slug = strings.TrimSpace(doc.Slug)
		}
		if Subtitle == "" {
			Subtitle = strings.TrimSpace(doc.Subtitle)
		}
		if Version == "" {
			Version = strings.TrimSpace(doc.Version)
		}
		if Repo == "" {
			Repo = strings.Trim(strings.TrimSpace(doc.Repo), "/")
		}
		if DatenDir == "" {
			DatenDir = strings.Trim(strings.TrimSpace(doc.DatenDir), "/")
		}
		if DatenBranch == "" {
			DatenBranch = strings.TrimSpace(doc.DatenBranch)
		}
		return
	}
}

// NameVersion returns "<Name> <Version>".
func NameVersion() string {
	if Version == "" {
		return Name
	}
	return Name + " " + Version
}

// RepoURL returns the HTTPS GitHub repository URL.
func RepoURL() string {
	if Repo == "" {
		return ""
	}
	return "https://github.com/" + Repo
}

// DatenURL returns the HTTPS raw URL of the daten/ directory.
func DatenURL() string {
	if Repo == "" {
		return ""
	}
	br := DatenBranch
	if br == "" {
		br = "main"
	}
	dd := DatenDir
	if dd == "" {
		dd = "daten"
	}
	return "https://raw.githubusercontent.com/" + Repo + "/" + br + "/" + dd
}

// ReleasesURL returns the HTTPS GitHub releases URL.
func ReleasesURL() string {
	if Repo == "" {
		return ""
	}
	return "https://github.com/" + Repo + "/releases"
}

// UserAgent returns a generic, privacy-safe HTTP User-Agent without device identifiers.
func UserAgent() string {
	major := "1"
	if p := strings.Split(Version, "."); len(p) > 0 && p[0] != "" {
		major = p[0]
	}
	if Name == "" {
		return "VDR-Client/" + major
	}
	return Name + "/" + major
}
