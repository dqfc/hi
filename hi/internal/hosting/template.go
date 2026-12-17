package hosting

import (
	"encoding/json"
	"errors"
	"fmt"
	"regexp"
	"strconv"
	"strings"

	"github.com/dop251/goja"
)

// ScriptExt is the ending of JavaScript pages, which run on this computer.
const ScriptExt = ".jshtml"

// script is a page translated to JavaScript: one function that writes the page.
type script struct {
	prog  *goja.Program
	lines []int // line of the page for each line of the program
}

// The parts of a block that follow an earlier one, as in <% } %> <% else { %>.
var continues = regexp.MustCompile(`^\s*(else|catch|finally|case|default)\b`)

// translate turns a page into a program. <% %> holds code, <%= %> writes a value
// made safe for HTML, <%- %> writes it as it is, and <%-- --%> is a comment.
func translate(name, page string) (*script, error) {
	page = strings.TrimPrefix(page, "\ufeff")
	var out strings.Builder
	lines := []int{0} // lines are counted from 1
	add := func(code string, line int, text bool) {
		out.WriteString(code + "\n")
		for i := range strings.Count(code, "\n") + 1 {
			if text {
				i = 0
			}
			lines = append(lines, line+i)
		}
	}
	add("(function(include, data, $write, $escape) {", 1, true)
	line := 1
	for page != "" {
		text, rest, tag := strings.Cut(page, "<%")
		next := ""
		if tag {
			next = rest
		}
		if text != "" && !(strings.TrimSpace(text) == "" && continues.MatchString(next)) {
			b, err := json.Marshal(text)
			if err != nil {
				return nil, err
			}
			add("$write("+string(b)+")", line, true)
		}
		line += strings.Count(text, "\n")
		if !tag {
			break
		}
		if strings.HasPrefix(rest, "%") { // <%% writes <%
			add(`$write("<%")`, line, true)
			page = rest[1:]
			continue
		}
		end := "%>"
		if strings.HasPrefix(rest, "--") {
			end = "--%>"
		}
		code, after, ok := strings.Cut(rest, end)
		if !ok {
			return nil, fmt.Errorf("%s line %d: %s is missing", name, line, end)
		}
		kind := byte(0)
		if code != "" && end == "%>" {
			kind = code[0]
		}
		switch {
		case end == "--%>", kind == '#':
		case kind == '=', kind == '-':
			f := "$escape("
			if kind == '-' {
				f = "$write("
			}
			add(f+strings.TrimRight(strings.TrimSpace(code[1:]), ";")+"\n)", line+strings.Count(code[1:], "\n")-strings.Count(strings.TrimLeft(code[1:], " \t\r\n"), "\n"), false)
		default:
			add(code, line, false)
		}
		line += strings.Count(code, "\n")
		if kind != '=' && kind != '-' { // the end of a line of code is not part of the page
			if rest, ok := strings.CutPrefix(after, "\r\n"); ok {
				after = rest
				line++
			} else if rest, ok := strings.CutPrefix(after, "\n"); ok {
				after = rest
				line++
			}
		}
		page = after
	}
	out.WriteString("})")
	lines = append(lines, line)
	s := &script{lines: lines}
	prog, err := goja.Compile(name, out.String(), false)
	if err != nil {
		return nil, errors.New(name + s.describe(err.Error()))
	}
	s.prog = prog
	return s, nil
}

var syntaxLine = regexp.MustCompile(` at [^\n]*?:(\d+):\d+`)

// describe puts the line of the page into a message about the program.
func (s *script) describe(msg string) string {
	m := syntaxLine.FindStringSubmatchIndex(msg)
	if m == nil {
		return ": " + msg
	}
	n, _ := strconv.Atoi(msg[m[2]:m[3]])
	return fmt.Sprintf(" line %d: %s", s.line(n), msg[:m[0]])
}

func (s *script) line(n int) int { return s.lines[min(max(n, 0), len(s.lines)-1)] }
