// SPDX-License-Identifier: GPL-2.0-only
// Loads product name, subtitle, version and repository address strictly from
// the single source of truth (/etc/produkt.json or build ldflags).
package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
)

var (
	prodName        string
	prodSlug        string
	prodSubtitle    string
	prodVersion     string
	prodRepo        string
	prodDatenDir    string
	prodDatenBranch string
)

type produktDoc struct {
	Name        string `json:"name"`
	Slug        string `json:"slug"`
	Subtitle    string `json:"subtitle"`
	Version     string `json:"version"`
	Repo        string `json:"repo"`
	DatenDir    string `json:"daten_dir"`
	DatenBranch string `json:"daten_branch"`
}

func loadProdukt() {
	if prodName != "" && prodVersion != "" && prodRepo != "" {
		return
	}
	candidates := []string{os.Getenv("PRODUKT_JSON"), "/etc/produkt.json"}
	if cwd, err := os.Getwd(); err == nil {
		dir := cwd
		for i := 0; i < 6; i++ {
			candidates = append(candidates, filepath.Join(dir, "produkt.json"))
			p := filepath.Dir(dir)
			if p == dir {
				break
			}
			dir = p
		}
	}
	for _, p := range candidates {
		if strings.TrimSpace(p) == "" {
			continue
		}
		raw, err := os.ReadFile(p)
		if err != nil {
			continue
		}
		var doc produktDoc
		if json.Unmarshal(raw, &doc) != nil || strings.TrimSpace(doc.Name) == "" {
			continue
		}
		if prodName == "" {
			prodName = strings.TrimSpace(doc.Name)
		}
		if prodSlug == "" {
			prodSlug = strings.TrimSpace(doc.Slug)
		}
		if prodSubtitle == "" {
			prodSubtitle = strings.TrimSpace(doc.Subtitle)
		}
		if prodVersion == "" {
			prodVersion = strings.TrimSpace(doc.Version)
		}
		if prodRepo == "" {
			prodRepo = strings.Trim(strings.TrimSpace(doc.Repo), "/")
		}
		if prodDatenDir == "" {
			prodDatenDir = strings.Trim(strings.TrimSpace(doc.DatenDir), "/")
		}
		if prodDatenBranch == "" {
			prodDatenBranch = strings.TrimSpace(doc.DatenBranch)
		}
		return
	}
}

func productNameVersion() string {
	loadProdukt()
	if prodVersion == "" {
		return prodName
	}
	return prodName + " " + prodVersion
}

func productRepoURL() string {
	loadProdukt()
	if prodRepo == "" {
		return ""
	}
	return "https://github.com/" + prodRepo
}
