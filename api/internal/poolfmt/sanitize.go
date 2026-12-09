package poolfmt

import "cashstratumapi/internal/textsafe"

// The pool's files carry strings that miners chose (worker names, user
// agents) and, in files written by older pools, may hold control bytes or
// terminal escapes. Every parser in this package hands its strings through
// textsafe.Clean so no consumer has to.

func cleanOpt(o *Opt[string]) {
	if o.OK {
		o.V = textsafe.Clean(o.V)
	}
}

func (r *RejectStats) clean() { cleanOpt(&r.LastReason) }

func (e *Event) clean() {
	for _, p := range []*string{
		&e.ClientID, &e.Address, &e.User, &e.Worker, &e.Name,
		&e.Hash, &e.Protocol, &e.Message, &e.Extra, &e.WStat.Name,
	} {
		*p = textsafe.Clean(*p)
	}
	cleanOpt(&e.Reason)
	e.Stats.Reject.clean()
	e.WStat.Reject.clean()
	cleanOpt(&e.WStat.LastDisconnectReason)
}

func (s *Share) clean() {
	for _, p := range []*string{
		&s.Enonce1, &s.Nonce2, &s.Nonce, &s.NTime, &s.Hash, &s.Error,
		&s.CreateDate, &s.CreateBy, &s.CreateCode, &s.CreateInet,
		&s.WorkerName, &s.UserName, &s.Address, &s.Agent, &s.VersionMask,
	} {
		*p = textsafe.Clean(*p)
	}
}

func (h *SolveHeader) clean() {
	for _, p := range []*string{
		&h.Preserved, &h.Source, &h.Hash, &h.ZMQHash, &h.Finder,
		&h.Outcome, &h.OutcomeDetail, &h.Window,
	} {
		*p = textsafe.Clean(*p)
	}
}

func (e *SolveIndexEntry) clean() {
	for _, p := range []*string{&e.Hash, &e.Outcome, &e.Finder, &e.ContextFile} {
		*p = textsafe.Clean(*p)
	}
}
