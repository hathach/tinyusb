#ifndef TUSB_XHCI_API_H_
#define TUSB_XHCI_API_H_

#ifdef __cplusplus
extern "C" {
#endif

  //--------------------------------------------------------------------+
  // API Implemented by XHCI
  //--------------------------------------------------------------------+

  // Initialize EHCI driver
  bool xhci_init(void);

#ifdef __cplusplus
}
#endif

#endif
