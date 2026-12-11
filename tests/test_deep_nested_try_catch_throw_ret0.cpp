// Deeply nested try/catch and a glvalue throw exercise the recursive statement
// normalization path while the exception copy checks run at every handler.
struct Payload {
	int value;
};

int main() {
	try {
		try {
			try {
				try {
					try {
						try {
							try {
								try {
									try {
										try {
											try {
												try {
													try {
														try {
															try {
																try {
																	try {
																		try {
																			try {
																				try {
																					try {
																						try {
																							try {
																								try {
																									try {
																										try {
																											try {
																												try {
																													try {
																														try {
																															try {
																																try {
																																	try {
																																		try {
																																			try {
																																				try {
																																					try {
																																						try {
																																							try {
																																								try {
																																									try {
																																										try {
																																											try {
																																												try {
																																													try {
																																														try {
																																															try {
																																																try {
																																																	try {
																																																		try {
																																																			try {
																																																				try {
																																																					try {
																																																						try {
																																																							try {
																																																								try {
																																																									try {
																																																										try {
																																																											try {
																																																												try {
																																																													try {
																																																														try {
																																																															try {
																																																																try {
																																																																	try {
																																																																		try {
																																																																			try {
																																																																				try {
																																																																					try {
																																																																						try {
																																																																							try {
																																																																								try {
																																																																									try {
																																																																										try {
																																																																											try {
																																																																												try {
																																																																													try {
																																																																														try {
																																																																															try {
																																																																																try {
																																																																																	try {
																																																																																		try {
																																																																																			try {
																																																																																				try {
																																																																																					try {
																																																																																						try {
																																																																																							try {
																																																																																								try {
																																																																																									try {
																																																																																										try {
																																																																																											try {
																																																																																												try {
																																																																																													try {
																																																																																														try {
																																																																																															try {
																																																																																																try {
																																																																																																	try {
																																																																																																		try {
																																																																																																			try {
																																																																																																				try {
																																																																																																					try {
																																																																																																						try {
																																																																																																							try {
																																																																																																								try {
																																																																																																									try {
																																																																																																										try {
																																																																																																											try {
																																																																																																												try {
																																																																																																													try {
																																																																																																														try {
																																																																																																															try {
																																																																																																																try {
																																																																																																																	try {
																																																																																																																		try {
																																																																																																																			try {
																																																																																																																				try {
																																																																																																																					try {
																																																																																																																						try {
																																																																																																																							try {
																																																																																																																								try {
																																																																																																																									try {
																																																																																																																										try {
																																																																																																																											try {
																																																																																																																												try {
																																																																																																																													try {
																																																																																																																														try {
																																																																																																																															try {
																																																																																																																																try {
																																																																																																																																	Payload payload{42};
																																																																																																																																	throw payload;
																																																																																																																																} catch (Payload caught) {
																																																																																																																																	return caught.value - 42;
																																																																																																																																}
																																																																																																																															} catch (Payload caught) {
																																																																																																																																throw;
																																																																																																																															}
																																																																																																																														} catch (Payload caught) {
																																																																																																																															throw;
																																																																																																																														}
																																																																																																																													} catch (Payload caught) {
																																																																																																																														throw;
																																																																																																																													}
																																																																																																																												} catch (Payload caught) {
																																																																																																																													throw;
																																																																																																																												}
																																																																																																																											} catch (Payload caught) {
																																																																																																																												throw;
																																																																																																																											}
																																																																																																																										} catch (Payload caught) {
																																																																																																																											throw;
																																																																																																																										}
																																																																																																																									} catch (Payload caught) {
																																																																																																																										throw;
																																																																																																																									}
																																																																																																																								} catch (Payload caught) {
																																																																																																																									throw;
																																																																																																																								}
																																																																																																																							} catch (Payload caught) {
																																																																																																																								throw;
																																																																																																																							}
																																																																																																																						} catch (Payload caught) {
																																																																																																																							throw;
																																																																																																																						}
																																																																																																																					} catch (Payload caught) {
																																																																																																																						throw;
																																																																																																																					}
																																																																																																																				} catch (Payload caught) {
																																																																																																																					throw;
																																																																																																																				}
																																																																																																																			} catch (Payload caught) {
																																																																																																																				throw;
																																																																																																																			}
																																																																																																																		} catch (Payload caught) {
																																																																																																																			throw;
																																																																																																																		}
																																																																																																																	} catch (Payload caught) {
																																																																																																																		throw;
																																																																																																																	}
																																																																																																																} catch (Payload caught) {
																																																																																																																	throw;
																																																																																																																}
																																																																																																															} catch (Payload caught) {
																																																																																																																throw;
																																																																																																															}
																																																																																																														} catch (Payload caught) {
																																																																																																															throw;
																																																																																																														}
																																																																																																													} catch (Payload caught) {
																																																																																																														throw;
																																																																																																													}
																																																																																																												} catch (Payload caught) {
																																																																																																													throw;
																																																																																																												}
																																																																																																											} catch (Payload caught) {
																																																																																																												throw;
																																																																																																											}
																																																																																																										} catch (Payload caught) {
																																																																																																											throw;
																																																																																																										}
																																																																																																									} catch (Payload caught) {
																																																																																																										throw;
																																																																																																									}
																																																																																																								} catch (Payload caught) {
																																																																																																									throw;
																																																																																																								}
																																																																																																							} catch (Payload caught) {
																																																																																																								throw;
																																																																																																							}
																																																																																																						} catch (Payload caught) {
																																																																																																							throw;
																																																																																																						}
																																																																																																					} catch (Payload caught) {
																																																																																																						throw;
																																																																																																					}
																																																																																																				} catch (Payload caught) {
																																																																																																					throw;
																																																																																																				}
																																																																																																			} catch (Payload caught) {
																																																																																																				throw;
																																																																																																			}
																																																																																																		} catch (Payload caught) {
																																																																																																			throw;
																																																																																																		}
																																																																																																	} catch (Payload caught) {
																																																																																																		throw;
																																																																																																	}
																																																																																																} catch (Payload caught) {
																																																																																																	throw;
																																																																																																}
																																																																																															} catch (Payload caught) {
																																																																																																throw;
																																																																																															}
																																																																																														} catch (Payload caught) {
																																																																																															throw;
																																																																																														}
																																																																																													} catch (Payload caught) {
																																																																																														throw;
																																																																																													}
																																																																																												} catch (Payload caught) {
																																																																																													throw;
																																																																																												}
																																																																																											} catch (Payload caught) {
																																																																																												throw;
																																																																																											}
																																																																																										} catch (Payload caught) {
																																																																																											throw;
																																																																																										}
																																																																																									} catch (Payload caught) {
																																																																																										throw;
																																																																																									}
																																																																																								} catch (Payload caught) {
																																																																																									throw;
																																																																																								}
																																																																																							} catch (Payload caught) {
																																																																																								throw;
																																																																																							}
																																																																																						} catch (Payload caught) {
																																																																																							throw;
																																																																																						}
																																																																																					} catch (Payload caught) {
																																																																																						throw;
																																																																																					}
																																																																																				} catch (Payload caught) {
																																																																																					throw;
																																																																																				}
																																																																																			} catch (Payload caught) {
																																																																																				throw;
																																																																																			}
																																																																																		} catch (Payload caught) {
																																																																																			throw;
																																																																																		}
																																																																																	} catch (Payload caught) {
																																																																																		throw;
																																																																																	}
																																																																																} catch (Payload caught) {
																																																																																	throw;
																																																																																}
																																																																															} catch (Payload caught) {
																																																																																throw;
																																																																															}
																																																																														} catch (Payload caught) {
																																																																															throw;
																																																																														}
																																																																													} catch (Payload caught) {
																																																																														throw;
																																																																													}
																																																																												} catch (Payload caught) {
																																																																													throw;
																																																																												}
																																																																											} catch (Payload caught) {
																																																																												throw;
																																																																											}
																																																																										} catch (Payload caught) {
																																																																											throw;
																																																																										}
																																																																									} catch (Payload caught) {
																																																																										throw;
																																																																									}
																																																																								} catch (Payload caught) {
																																																																									throw;
																																																																								}
																																																																							} catch (Payload caught) {
																																																																								throw;
																																																																							}
																																																																						} catch (Payload caught) {
																																																																							throw;
																																																																						}
																																																																					} catch (Payload caught) {
																																																																						throw;
																																																																					}
																																																																				} catch (Payload caught) {
																																																																					throw;
																																																																				}
																																																																			} catch (Payload caught) {
																																																																				throw;
																																																																			}
																																																																		} catch (Payload caught) {
																																																																			throw;
																																																																		}
																																																																	} catch (Payload caught) {
																																																																		throw;
																																																																	}
																																																																} catch (Payload caught) {
																																																																	throw;
																																																																}
																																																															} catch (Payload caught) {
																																																																throw;
																																																															}
																																																														} catch (Payload caught) {
																																																															throw;
																																																														}
																																																													} catch (Payload caught) {
																																																														throw;
																																																													}
																																																												} catch (Payload caught) {
																																																													throw;
																																																												}
																																																											} catch (Payload caught) {
																																																												throw;
																																																											}
																																																										} catch (Payload caught) {
																																																											throw;
																																																										}
																																																									} catch (Payload caught) {
																																																										throw;
																																																									}
																																																								} catch (Payload caught) {
																																																									throw;
																																																								}
																																																							} catch (Payload caught) {
																																																								throw;
																																																							}
																																																						} catch (Payload caught) {
																																																							throw;
																																																						}
																																																					} catch (Payload caught) {
																																																						throw;
																																																					}
																																																				} catch (Payload caught) {
																																																					throw;
																																																				}
																																																			} catch (Payload caught) {
																																																				throw;
																																																			}
																																																		} catch (Payload caught) {
																																																			throw;
																																																		}
																																																	} catch (Payload caught) {
																																																		throw;
																																																	}
																																																} catch (Payload caught) {
																																																	throw;
																																																}
																																															} catch (Payload caught) {
																																																throw;
																																															}
																																														} catch (Payload caught) {
																																															throw;
																																														}
																																													} catch (Payload caught) {
																																														throw;
																																													}
																																												} catch (Payload caught) {
																																													throw;
																																												}
																																											} catch (Payload caught) {
																																												throw;
																																											}
																																										} catch (Payload caught) {
																																											throw;
																																										}
																																									} catch (Payload caught) {
																																										throw;
																																									}
																																								} catch (Payload caught) {
																																									throw;
																																								}
																																							} catch (Payload caught) {
																																								throw;
																																							}
																																						} catch (Payload caught) {
																																							throw;
																																						}
																																					} catch (Payload caught) {
																																						throw;
																																					}
																																				} catch (Payload caught) {
																																					throw;
																																				}
																																			} catch (Payload caught) {
																																				throw;
																																			}
																																		} catch (Payload caught) {
																																			throw;
																																		}
																																	} catch (Payload caught) {
																																		throw;
																																	}
																																} catch (Payload caught) {
																																	throw;
																																}
																															} catch (Payload caught) {
																																throw;
																															}
																														} catch (Payload caught) {
																															throw;
																														}
																													} catch (Payload caught) {
																														throw;
																													}
																												} catch (Payload caught) {
																													throw;
																												}
																											} catch (Payload caught) {
																												throw;
																											}
																										} catch (Payload caught) {
																											throw;
																										}
																									} catch (Payload caught) {
																										throw;
																									}
																								} catch (Payload caught) {
																									throw;
																								}
																							} catch (Payload caught) {
																								throw;
																							}
																						} catch (Payload caught) {
																							throw;
																						}
																					} catch (Payload caught) {
																						throw;
																					}
																				} catch (Payload caught) {
																					throw;
																				}
																			} catch (Payload caught) {
																				throw;
																			}
																		} catch (Payload caught) {
																			throw;
																		}
																	} catch (Payload caught) {
																		throw;
																	}
																} catch (Payload caught) {
																	throw;
																}
															} catch (Payload caught) {
																throw;
															}
														} catch (Payload caught) {
															throw;
														}
													} catch (Payload caught) {
														throw;
													}
												} catch (Payload caught) {
													throw;
												}
											} catch (Payload caught) {
												throw;
											}
										} catch (Payload caught) {
											throw;
										}
									} catch (Payload caught) {
										throw;
									}
								} catch (Payload caught) {
									throw;
								}
							} catch (Payload caught) {
								throw;
							}
						} catch (Payload caught) {
							throw;
						}
					} catch (Payload caught) {
						throw;
					}
				} catch (Payload caught) {
					throw;
				}
			} catch (Payload caught) {
				throw;
			}
		} catch (Payload caught) {
			throw;
		}
	} catch (Payload caught) {
		throw;
	}
	return 1;
}
