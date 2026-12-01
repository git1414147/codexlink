//go:build !screenonly

package main

import _ "embed"

//go:embed terminal.gz
var terminal []byte
