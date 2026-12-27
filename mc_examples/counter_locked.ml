(* Concurrent counter WITH a Mutex lock.
   All increments are protected by Mutex.protect, so no updates are lost.
   Passes under both granularity=sync and granularity=full. *)

let num_domains = 2
let increments_per_domain = 3

let () =
  let counter = ref 0 in
  let lock = Mutex.create () in
  let worker () =
    for _ = 1 to increments_per_domain do
      Mutex.protect lock (fun () ->
        let v = !counter in
        counter := v + 1)
    done
  in
  let domains = Array.init num_domains (fun _ -> Domain.spawn worker) in
  Array.iter Domain.join domains;
  let expected = num_domains * increments_per_domain in
  if !counter <> expected then begin
    Printf.eprintf "[counter_locked] BUG: counter = %d, expected %d\n%!"
      !counter expected;
    exit 1
  end
