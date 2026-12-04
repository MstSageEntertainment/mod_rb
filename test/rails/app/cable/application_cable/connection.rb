# Stage D (RBTEST_CABLE=1 only; app/cable is ignored otherwise).
module ApplicationCable
  # No identification: the rows only need subscribe, echo and broadcast.
  class Connection < ActionCable::Connection::Base
  end
end
