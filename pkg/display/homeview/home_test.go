package homeview

import (
	"context"
	"encoding/json"
	"slices"
	"testing"

	"github.com/ygelfand/libcountertop/pkg/display/menu"
	"github.com/ygelfand/libcountertop/pkg/display/shell"
	"github.com/ygelfand/libcountertop/pkg/homeassistant"
	"github.com/ygelfand/libcountertop/pkg/homeassistant/homecontrol"
	"github.com/ygelfand/libcountertop/pkg/homeassistant/states"
	"github.com/ygelfand/libcountertop/pkg/say"
	"github.com/ygelfand/libcountertop/pkg/settings/schema"
)

type house struct{ home schema.Home }

func (h *house) Read() schema.Home                      { return h.home }
func (h *house) Update(change func(*schema.Home)) error { change(&h.home); return nil }

func (*house) Connected() bool              { return true }
func (*house) Access() homeassistant.Access { return homeassistant.Allowed }
func (*house) Probe()                       {}
func (*house) Enable(bool)                  {}
func (*house) Labels(context.Context) ([]homeassistant.Label, error) {
	return nil, nil
}

func (*house) Entities(
	context.Context,
	homeassistant.Filter,
) ([]homeassistant.Entity, error) {
	return nil, nil
}
func (*house) Call(context.Context, string, map[string]string) error { return nil }
func (*house) Perform(context.Context, string, map[string]string, map[string]string) error {
	return nil
}
func (*house) Template(context.Context, string) (json.RawMessage, error) { return nil, nil }
func (*house) Watch(func(homeassistant.Access)) func()                   { return func() {} }
func (*house) Follow(e, a string) *states.Value {
	return &states.Value{Entity: e, Attribute: a}
}

type saver schema.SaverMode

func (s saver) Saver() schema.SaverMode { return schema.SaverMode(s) }
func (saver) SetSaver(schema.SaverMode) {}

type visuals struct{}

func (visuals) LocalRows() ([]menu.Row, []func(int))   { return nil, nil }
func (visuals) CompactClockRow() (menu.Row, func(int)) { return menu.Row{}, nil }
func (visuals) WeatherRow() (menu.Row, func(int))      { return menu.Row{}, nil }

func TestTheHAScreensaverBringsItsRowsInEveryMode(t *testing.T) {
	for _, mode := range schema.HomeModes() {
		for _, chosen := range schema.SaverModes() {
			t.Run(string(mode)+" with "+string(chosen), func(t *testing.T) {
				h := &house{home: schema.DefaultHome()}
				h.home.Enabled, h.home.Mode = true, mode
				view := New(Dependencies{
					Engine: homecontrol.New(homecontrol.Dependencies{
						Settings: h, Client: h, States: h, Shell: shell.New(),
					}),
					Client:  h,
					Name:    func() string { return "panel" },
					Saver:   saver(chosen),
					Visuals: visuals{},
					Lovelace: func(home, saver bool) ([]menu.Row, []func(int)) {
						var rows []menu.Row
						if home {
							rows = append(rows, menu.Row{Label: "dashboard picks"})
						}
						if saver {
							rows = append(rows, menu.Row{Label: "saver picks"})
						}
						return rows, make([]func(int), len(rows))
					},
				})
				rows, taps := view.dashboardRows()
				if len(rows) != len(taps) {
					t.Fatalf("%d rows and %d taps", len(rows), len(taps))
				}
				var labels []string
				for _, r := range rows {
					labels = append(labels, r.Label)
				}
				want := []string{say.T("home.saver")}
				if mode == schema.HomeLovelace {
					want = append(want, "dashboard picks")
				}
				if chosen == schema.SaverLovelace {
					want = append(want, "saver picks")
				}
				at := max(slices.Index(labels, want[0]), 0)
				got := slices.DeleteFunc(slices.Clone(labels), func(s string) bool {
					return !slices.Contains([]string{want[0], "dashboard picks", "saver picks"}, s)
				})
				if !slices.Equal(got, want) ||
					!slices.Equal(labels[at:min(at+len(want), len(labels))], want) {
					t.Errorf("rows %q, want %q together", labels, want)
				}
			})
		}
	}
}
