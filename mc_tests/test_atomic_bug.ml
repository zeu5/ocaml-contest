(* Test 3: Check-then-act atomicity violation on Atomic.t (caught in sync mode) *)
let () =
  let counter = Atomic.make 0 in
  let buggy_inc () =
    let v = Atomic.get counter in
    Atomic.set counter (v + 1)
  in
  let d1 = Domain.spawn buggy_inc in
  let d2 = Domain.spawn buggy_inc in
  Domain.join d1;
  Domain.join d2;
  let final = Atomic.get counter in
  if final <> 2 then begin
    Printf.eprintf "Atomicity violation: counter = %d (expected 2)\n%!" final;
    exit 1
  end
