(* Lock-free concurrent counter using Atomic.fetch_and_add.
   Each increment is a single atomic RMW operation.
   Passes under both granularity=sync and granularity=full. *)

let num_domains = 2
let increments_per_domain = 3

let () =
  let counter = Atomic.make 0 in
  let worker () =
    for _ = 1 to increments_per_domain do
      ignore (Atomic.fetch_and_add counter 1)
    done
  in
  let domains = Array.init num_domains (fun _ -> Domain.spawn worker) in
  Array.iter Domain.join domains;
  let expected = num_domains * increments_per_domain in
  let final = Atomic.get counter in
  if final <> expected then begin
    Printf.eprintf "[counter_atomic] BUG: counter = %d, expected %d\n%!"
      final expected;
    exit 1
  end
